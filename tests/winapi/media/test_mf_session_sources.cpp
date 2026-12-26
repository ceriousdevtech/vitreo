// The aggregate media source, replaying mf_m6_session_probe{64,32} "==
// Session aggregate source" in the probe's row formats
// (tools/oracle_probe/mf_m6_seq_sections.c).
//
// Comparison rules (each a recorded fact the test states, not a tolerance):
//  - "direct GetRate after SetRate(2.0)" and "direct member GetRate after
//    aggregate SetRate(2.0)" are read while the rate change is in flight
//    (the second differs between the recorded runs): not compared.
//  - The aggregate presentation descriptor's per-instance unnamed key (an
//    IUnknown under a GUID that differs per run: the segment context) is
//    counted; its dump row names the run's GUID and is not compared.
//  - IMarshal is answered through the fixture's free-threaded marshaler
//    (MfMarshalHooks), as recorded.
#include "mf_session_test_fixture.hpp"
#include "vitreo/com_iids.hpp"

#include "winapi/media/mf/mf_aggregate_source.hpp"
#include "winapi/media/mf/mf_topology.hpp"
#include "winapi/media/mfplat/mf_collection.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"

#include <chrono>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {
using namespace vitreo::winapi::mfsessiontest;

// IMFCollection AddElement 5, RemoveAllElements 8; IMFMediaSource Start 9,
// Stop 10, Pause 11; IMFMediaEventGenerator GetEvent 3; IMFMediaStream
// GetMediaSource 7, GetStreamDescriptor 8, RequestSample 9;
// IMFPresentationDescriptor SelectStream 35, DeselectStream 36;
// IMFStreamDescriptor GetMediaTypeHandler 34; IMFMediaTypeHandler
// GetMediaTypeCount 4, GetMediaTypeByIndex 5, SetCurrentMediaType 6,
// GetCurrentMediaType 7; IMFAttributes GetUINT64 8, GetCount 30,
// GetItemByIndex 31, CopyAllItems 32; IMFMediaSourceEx GetSourceAttributes
// 13, GetStreamAttributes 14, SetD3DManager 15; IMFGetService 3;
// IMFRateSupport 3-5; IMFRateControl 3-4; IMFSample GetSampleTime 35
// (mfidl.h, mfobjects.h).
enum : u32 {
    CollAdd = 5, CollRemoveAll = 8, SrcStart = 9, SrcStop = 10, SrcPause = 11, GenGetEvent = 3, StGetSource = 7,
    StGetSd = 8, StRequest = 9, PdSelect = 35, PdDeselect = 36, SdHandler = 34, SdGetId = 33, HCount = 4, HByIndex = 5,
    HSetCurrent = 6, HGetCurrent = 7, AGetUint64 = 8, AGetCount = 30, AGetByIndex = 31, ACopyAll = 32,
    ExSourceAttrs = 13, ExStreamAttrs = 14, ExSetD3D = 15, GsGetService = 3, RsSlowest = 3, RsFastest = 4,
    RsIsSupported = 5, RcSet = 3, RcGet = 4, SmpTime = 35,
};

const MfGuid kIidUnknown = kIID_IUnknown;

const char* src_event_name(u32 t) {
    using namespace mfsrc;
    switch (t) {
        case kMeError: return "MEError";
        case kMeSourceStarted: return "MESourceStarted";
        case kMeStreamStarted: return "MEStreamStarted";
        case kMeSourceSeeked: return "MESourceSeeked";
        case kMeStreamSeeked: return "MEStreamSeeked";
        case kMeNewStream: return "MENewStream";
        case kMeUpdatedStream: return "MEUpdatedStream";
        case kMeSourceStopped: return "MESourceStopped";
        case kMeStreamStopped: return "MEStreamStopped";
        case kMeSourcePaused: return "MESourcePaused";
        case kMeStreamPaused: return "MEStreamPaused";
        case kMeEndOfPresentation: return "MEEndOfPresentation";
        case kMeEndOfStream: return "MEEndOfStream";
        case kMeMediaSample: return "MEMediaSample";
        case kMeStreamTick: return "MEStreamTick";
        case kMeSourceRateChanged: return "MESourceRateChanged";
        case kMeSourceCharacteristicsChanged: return "MESourceCharacteristicsChanged";
        default: return "MEUnknown";
    }
}

const char* vt_text(u16 vt) {
    switch (vt) {
        case 0: return "VT_EMPTY";
        case 4: return "VT_R4";
        case 13: return "VT_UNKNOWN";
        case 20: return "VT_I8";
        default: return "VT_?";
    }
}

std::string chars_text(u32 c) {
    static const std::pair<u32, const char*> k[] = {
        {0x1, "MFMEDIASOURCE_IS_LIVE"}, {0x2, "MFMEDIASOURCE_CAN_SEEK"}, {0x4, "MFMEDIASOURCE_CAN_PAUSE"},
        {0x8, "MFMEDIASOURCE_HAS_SLOW_SEEK"}, {0x10, "MFMEDIASOURCE_HAS_MULTIPLE_PRESENTATIONS"},
        {0x20, "MFMEDIASOURCE_CAN_SKIPFORWARD"}, {0x40, "MFMEDIASOURCE_CAN_SKIPBACKWARD"},
        {0x80, "MFMEDIASOURCE_DOES_NOT_USE_NETWORK"}};
    if (c == 0) return "0";
    std::string s;
    for (const auto& [bit, n] : k)
        if (c & bit) s += (s.empty() ? "" : "|") + std::string(n);
    return s;
}

class MfAggregateSourceTest : public MfSessionTest {
protected:
    std::vector<std::string> got;

    void put(const std::string& r) { got.push_back(r); }
    void row(const std::string& n, u32 hr) { put(fmt("%s -> %08x", n.c_str(), hr)); }

    GuestAddr new_collection() {
        const GuestAddr o = out_ptr();
        EXPECT_EQ(mgr.collections().create(marshaler, o), 0u);
        return static_cast<GuestAddr>(rd_ptr(o));
    }
    GuestAddr source(const std::string& file) {
        Opened o = open(file);
        EXPECT_EQ(o.hr, 0u) << file;
        return o.cell;
    }
    u32 create(GuestAddr coll, GuestAddr& agg) {
        const GuestAddr o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        const u32 h = mf_create_aggregate_source(mgr, marshaler, coll, o);
        agg = h == 0 ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
        return h;
    }
    void shut(GuestAddr src) {
        if (!src) return;
        (void)call_slot(src, SrcShutdown, {});
        rel(src);
    }
    std::string same(GuestAddr a, GuestAddr b) {
        if (!a || !b) return "null";
        auto ua = mgr.runtime().table.find(a), ub = mgr.runtime().table.find(b);
        return ua && ub && ua->object == ub->object ? "same" : "other";
    }
    void chars_row(const std::string& n, GuestAddr s) {
        const GuestAddr p = alloc(4);
        (void)marshaler.write_u32(p, 0xCCCCCCCCu);
        const u32 h = call_slot(s, SrcGetCharacteristics, {p});
        const u32 c = rd32(p);
        put(fmt("%s -> %08x %s", n.c_str(), h, c == 0xCCCCCCCCu ? "unchanged" : chars_text(c).c_str()));
    }
    u32 sd_id_of(GuestAddr sd) {
        const GuestAddr p = alloc(4);
        (void)marshaler.write_u32(p, 0);
        (void)call_slot(sd, SdGetId, {p});
        return rd32(p);
    }
    bool is_video(GuestAddr sd) {
        const GuestAddr h = out_call(sd, SdGetHandler, {});
        const GuestAddr g = alloc(16);
        (void)call_slot(h, HMajor, {g});
        MfGuid major{};
        (void)MfAttributeStore::read_guid(marshaler, g, major);
        rel(h);
        return major == MFMediaType_Video;
    }
    /// seq_pd_rows.
    void pd_rows(const std::string& p, GuestAddr pd) {
        const GuestAddr cnt = alloc(4);
        (void)marshaler.write_u32(cnt, 0xCCCCCCCCu);
        const u32 h = call_slot(pd, PdCount, {cnt});
        const u32 n = rd32(cnt);
        put(fmt("%s PD stream count -> %08x %u", p.c_str(), h, n));
        std::string list;
        for (u32 i = 0; i < n && i < 8; ++i) {
            const GuestAddr ps = alloc(4), psd = out_ptr();
            (void)marshaler.write_u32(ps, 0);
            (void)call_slot(pd, PdByIndex, {i, ps, psd});
            const GuestAddr sd = static_cast<GuestAddr>(rd_ptr(psd));
            list += fmt("%s[%u] id=%u %s %s", list.empty() ? "" : " ", i, sd_id_of(sd), is_video(sd) ? "video" : "audio",
                        rd32(ps) ? "selected" : "deselected");
            rel(sd);
        }
        put(p + " PD streams: " + (list.empty() ? "none" : list));
        const GuestAddr v = alloc(8);
        const u32 dh = call_slot(pd, AGetUint64, {put_guid(mfsrc::MF_PD_DURATION), v});
        put(fmt("%s PD MF_PD_DURATION -> %08x %s", p.c_str(), dh,
                dh == 0 ? std::to_string(marshaler.read_u64(v).value_or(0)).c_str() : "-"));
    }
    /// seq_qi_rows.
    void qi_rows(const std::string& p, GuestAddr u) {
        const std::vector<std::pair<MfGuid, const char*>> k = {
            {mfsrc::kIidIMFMediaSource, "IMFMediaSource"},
            {mfsrc::kIidIMFMediaSourceEx, "IMFMediaSourceEx"},
            {mfsrc::kIidIMFMediaEventGenerator, "IMFMediaEventGenerator"},
            {ms::IID_IMFSequencerSource, "IMFSequencerSource"},
            {ms::IID_IMFMediaSourceTopologyProvider, "IMFMediaSourceTopologyProvider"},
            {mfsrc::kIidIMFGetService, "IMFGetService"},
            {mfsrc::kIidIMFRateControl, "IMFRateControl"},
            {mfsrc::kIidIMFRateSupport, "IMFRateSupport"},
            {mfsrc::kIidIMFMediaSourcePresentationProvider, "IMFMediaSourcePresentationProvider"},
            {mfsrc::kIidIMFAttributes, "IMFAttributes"},
            {mfsrc::kIidIMFShutdown, "IMFShutdown"},
            {kIID_IMarshal, "IMarshal"}};
        std::string yes, no;
        for (const auto& [iid, n] : k) {
            const GuestAddr o = out_ptr();
            const u32 h = mgr.runtime().query(marshaler, u, put_guid(iid), o);
            if (h == 0) {
                yes += (yes.empty() ? "" : ",") + std::string(n);
                rel(static_cast<GuestAddr>(rd_ptr(o)));
            } else {
                no += (no.empty() ? "" : ",") + std::string(n);
            }
        }
        put(p + " QI yes: " + (yes.empty() ? "none" : yes));
        put(p + " QI no: " + (no.empty() ? "none" : no));
    }
    /// agg_events: every event @p gen queues until it is quiet.
    void events_row(const std::string& n, GuestAddr gen, std::vector<GuestAddr>* streams = nullptr) {
        std::string list;
        auto last = std::chrono::steady_clock::now();
        const auto begin = last;
        for (;;) {
            u32 h = 0;
            const GuestAddr ev = out_call(gen, GenGetEvent, {1}, &h);
            const auto now = std::chrono::steady_clock::now();
            if (h != 0 || !ev) {
                if (now - last > std::chrono::milliseconds(150) || now - begin > std::chrono::seconds(5)) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            last = now;
            auto e = mgr.table().find_as<MfMediaEventObject>(ev);
            ASSERT_TRUE(e);
            const u32 t = e->type();
            const Item& v = e->value();
            std::string extra;
            if ((t == mfsrc::kMeNewStream || t == mfsrc::kMeUpdatedStream) && v.vt == kVtUnknown && v.punk) {
                const GuestAddr sd = out_call(v.punk, StGetSd, {});
                extra = fmt(" id=%u", sd ? sd_id_of(sd) : 0u);
                rel(sd);
                if (streams && t == mfsrc::kMeNewStream) {
                    mgr.runtime().add_ref(marshaler, v.punk);
                    streams->push_back(v.punk);
                }
            } else if (v.vt == kVtI8) {
                i64 x = 0;
                std::memcpy(&x, v.raw.data(), 8);
                extra = fmt(" %lld", static_cast<long long>(x));
            } else if (t == mfsrc::kMeMediaSample && v.vt == kVtUnknown && v.punk) {
                const GuestAddr p = alloc(8);
                (void)marshaler.write_u64(p, static_cast<u64>(-1));
                (void)call_slot(v.punk, SmpTime, {p});
                extra = fmt(" t=%lld", static_cast<long long>(marshaler.read_u64(p).value_or(0)));
            }
            list += fmt("%s%s[%08x %s%s]", list.empty() ? "" : ",", src_event_name(t), e->status(), vt_text(v.vt),
                        extra.c_str());
            rel(ev);
        }
        put(n + ": " + (list.empty() ? "none" : list));
    }
    u32 start_at(GuestAddr src, GuestAddr pd, i64 pos) {
        const GuestAddr pv = alloc(24);
        fill(pv, 24, 0);
        if (pos >= 0) {
            (void)marshaler.write_u16(pv, kVtI8);
            (void)marshaler.write_u64(pv + 8, static_cast<u64>(pos));
        }
        return call_slot(src, SrcStart, {pd, 0, pv});
    }
    GuestAddr service(GuestAddr obj, const MfGuid& svc, const MfGuid& iid, u32& h) {
        const GuestAddr gs = out_ptr();
        (void)marshaler.write_ptr(gs, 0);
        h = mgr.runtime().query(marshaler, obj, put_guid(mfsrc::kIidIMFGetService), gs);
        if (h != 0) return 0;
        const GuestAddr g = static_cast<GuestAddr>(rd_ptr(gs));
        const GuestAddr o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        h = call_slot(g, GsGetService, {put_guid(svc), put_guid(iid), o});
        rel(g);
        return h == 0 ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
    }
    std::string rate_text(u32 h, float f) { return fmt("-> %08x %.3f", h, static_cast<double>(f)); }
    float rd_f32(GuestAddr p) {
        const u32 b = rd32(p);
        float f = 0;
        std::memcpy(&f, &b, 4);
        return f;
    }
    u64 f32_arg(float f) {
        u32 b = 0;
        std::memcpy(&b, &f, 4);
        return b;
    }
    std::string get_rate(GuestAddr rc, u32* hr_out = nullptr) {
        const GuestAddr t = alloc(4), r = alloc(4);
        (void)marshaler.write_u32(t, 7);
        (void)marshaler.write_u32(r, static_cast<u32>(f32_arg(-1)));
        const u32 h = call_slot(rc, RcGet, {t, r});
        if (hr_out) *hr_out = h;
        return fmt("thin=%d rate=%.3f", static_cast<int>(rd32(t)), static_cast<double>(rd_f32(r)));
    }
    /// dump_attrs ("count" and each key; unnamed per-instance IUnknown keys
    /// are left out, see the file comment).
    void attr_count_row(const std::string& n, GuestAddr a) {
        const GuestAddr c = alloc(4);
        (void)call_slot(a, AGetCount, {c});
        put(fmt("%s: %u", n.c_str(), rd32(c)));
    }

    void direct_rows();
    void fresh_rows(const std::string& tag, i64 pos, bool desel_last);
    void member_deselected_rows();
};

void MfAggregateSourceTest::direct_rows() {
    const GuestAddr a = source("a.m4a"), v = source("v.mp4");
    const GuestAddr coll = new_collection();
    (void)call_slot(coll, CollAdd, {a});
    (void)call_slot(coll, CollAdd, {v});
    GuestAddr agg = 0;
    row("direct MFCreateAggregateSource", create(coll, agg));
    ASSERT_TRUE(agg);
    const GuestAddr apd = out_call(a, SrcCreatePD, {});
    u32 h = 0;
    const GuestAddr pd = out_call(agg, SrcCreatePD, {}, &h);
    row("direct CreatePresentationDescriptor", h);
    {
        const GuestAddr ps = alloc(4), o1 = out_ptr(), o2 = out_ptr();
        (void)call_slot(pd, PdByIndex, {0, ps, o1});
        (void)call_slot(apd, PdByIndex, {0, ps, o2});
        const GuestAddr sd = static_cast<GuestAddr>(rd_ptr(o1)), msd = static_cast<GuestAddr>(rd_ptr(o2));
        put("direct aggregate SD vs member SD: " + same(sd, msd));
        const GuestAddr hd = out_call(sd, SdHandler, {}), mh = out_call(msd, SdHandler, {});
        put("direct aggregate handler vs member handler: " + same(hd, mh));
        const GuestAddr c = alloc(4);
        h = call_slot(hd, HCount, {c});
        put(fmt("direct aggregate handler GetMediaTypeCount -> %08x %u", h, rd32(c)));
        const GuestAddr t0 = out_call(hd, HByIndex, {0}), mt0 = out_call(mh, HByIndex, {0});
        put("direct aggregate type 0 vs member type 0: " + same(t0, mt0));
        const GuestAddr cur = out_call(hd, HGetCurrent, {}, &h);
        row("direct aggregate handler GetCurrentMediaType", h);
        if (cur) {
            const GuestAddr mcur = out_call(mh, HGetCurrent, {});
            put("direct aggregate current vs member current: " + (mcur ? same(cur, mcur) : std::string("member none")));
            rel(mcur);
        }
        {
            const GuestAddr nt = ptype(MFMediaType_Audio, mft::MFAudioFormat_Float);
            (void)call_slot(t0, ACopyAll, {nt});
            row("direct aggregate handler SetCurrentMediaType(copy of type 0)", call_slot(hd, HSetCurrent, {nt}));
            const GuestAddr after = out_call(mh, HGetCurrent, {});
            put("direct member current after aggregate SetCurrentMediaType: " + (after ? same(after, nt) : std::string("none")));
            rel(after);
            rel(nt);
        }
        attr_count_row("direct aggregate SD attribute count", sd);
        attr_count_row("direct member SD attribute count", msd);
        rel(cur);
        rel(t0);
        rel(mt0);
        rel(hd);
        rel(mh);
        rel(sd);
        rel(msd);
    }
    // Deviation (file comment): no per-instance internal object, so one
    // attribute fewer than "direct aggregate PD attribute count: 2".
    attr_count_row("direct aggregate PD attribute count", pd);
    {
        const GuestAddr c = alloc(4);
        put(fmt("direct aggregate PD attr count -> %08x %u", call_slot(pd, AGetCount, {c}), rd32(c)));
        const GuestAddr v8 = alloc(8);
        (void)call_slot(pd, AGetUint64, {put_guid(mfsrc::MF_PD_DURATION), v8});
        const u64 d = marshaler.read_u64(v8).value_or(0);
        put(fmt("direct aggregate PD attr MF_PD_DURATION -> 00000000 u64=%u,%u", static_cast<u32>(d >> 32),
                static_cast<u32>(d)));
    }
    {
        // dump_attrs' count over the member's PD (its keys are M5's rows).
        const GuestAddr c = alloc(4);
        put(fmt("direct member PD attr count -> %08x %u", call_slot(apd, AGetCount, {c}), rd32(c)));
    }
    {
        const GuestAddr at = out_call(agg, ExSourceAttrs, {}, &h);
        const GuestAddr c = alloc(4);
        if (at) (void)call_slot(at, AGetCount, {c});
        put(fmt("direct GetSourceAttributes -> %08x %s", h, at ? fmt("count=%u", rd32(c)).c_str() : "NULL"));
        rel(at);
        GuestAddr sa = out_call(agg, ExStreamAttrs, {2}, &h);
        put(fmt("direct GetStreamAttributes(2) -> %08x %s", h, sa ? "object" : "NULL"));
        rel(sa);
        sa = out_call(agg, ExStreamAttrs, {1}, &h);
        put(fmt("direct GetStreamAttributes(1) -> %08x %s", h, sa ? "object" : "NULL"));
        rel(sa);
        row("direct SetD3DManager(NULL)", call_slot(agg, ExSetD3D, {0}));
    }
    {
        const GuestAddr rs = service(agg, mfsrc::MF_RATE_CONTROL_SERVICE, mfsrc::kIidIMFRateSupport, h);
        row("direct MFGetService(RATE_CONTROL, IMFRateSupport)", h);
        if (rs) {
            const GuestAddr f = alloc(4);
            auto q = [&](const char* n, u32 slot, u64 a1, u64 a2, u64 a3) {
                (void)marshaler.write_u32(f, static_cast<u32>(f32_arg(-1)));
                const u32 hh = call_slot(rs, slot, {a1, a2, a3 ? a3 : f});
                put(std::string(n) + " " + rate_text(hh, rd_f32(f)));
            };
            q("direct GetFastestRate(forward, unthinned)", RsFastest, 0, 0, 0);
            q("direct GetFastestRate(forward, thinned)", RsFastest, 0, 1, 0);
            q("direct GetSlowestRate(forward, unthinned)", RsSlowest, 0, 0, 0);
            q("direct GetFastestRate(reverse, unthinned)", RsFastest, 1, 0, 0);
            q("direct IsRateSupported(2.0)", RsIsSupported, 0, f32_arg(2.0f), 0);
            q("direct IsRateSupported(1000)", RsIsSupported, 0, f32_arg(1000.0f), 0);
            rel(rs);
        }
        const GuestAddr rc = service(agg, mfsrc::MF_RATE_CONTROL_SERVICE, mfsrc::kIidIMFRateControl, h);
        row("direct MFGetService(RATE_CONTROL, IMFRateControl)", h);
        if (rc) {
            u32 gh = 0;
            const std::string r0 = get_rate(rc, &gh);
            put(fmt("direct GetRate -> %08x %s", gh, r0.c_str()));
            row("direct SetRate(2.0)", call_slot(rc, RcSet, {0, f32_arg(2.0f)}));
            put("direct GetRate after SetRate(2.0): " + get_rate(rc));  // timing: not compared
            events_row("direct events after SetRate", agg);
            put("direct GetRate after the rate event: " + get_rate(rc));
            row("direct SetRate(thinned 2.0)", call_slot(rc, RcSet, {1, f32_arg(2.0f)}));
            events_row("direct events after SetRate(thinned 2.0)", agg);
            put("direct GetRate after SetRate(thinned 2.0): " + get_rate(rc));
            row("direct SetRate(-1.0)", call_slot(rc, RcSet, {0, f32_arg(-1.0f)}));
            row("direct GetRate(NULL, NULL)", call_slot(rc, RcGet, {0, 0}));
            put("direct member GetRate after aggregate SetRate(2.0): -");  // timing: not compared
            (void)call_slot(rc, RcSet, {0, f32_arg(1.0f)});
            events_row("direct events after SetRate(1.0)", agg);
            rel(rc);
        }
        const GuestAddr no = service(agg, MfGuid{}, mfsrc::kIidIMFRateControl, h);
        row("direct MFGetService(GUID_NULL, IMFRateControl)", h);
        rel(no);
    }
    std::vector<GuestAddr> st;
    row("direct Start(VT_I8 0)", start_at(agg, pd, 0));
    events_row("direct source events after Start", agg, &st);
    for (usize i = 0; i < st.size(); ++i) {
        const GuestAddr back = out_call(st[i], StGetSource, {});
        put(fmt("direct stream %zu GetMediaSource: %s", i, back ? same(back, agg).c_str() : "NULL"));
        rel(back);
        events_row(fmt("direct stream %zu events after Start", i), st[i]);
        row(fmt("direct stream %zu RequestSample(NULL)", i), call_slot(st[i], StRequest, {0}));
        events_row(fmt("direct stream %zu events after RequestSample", i), st[i]);
    }
    row("direct Pause", call_slot(agg, SrcPause, {}));
    events_row("direct source events after Pause", agg);
    for (usize i = 0; i < st.size(); ++i) events_row(fmt("direct stream %zu events after Pause", i), st[i]);
    row("direct Start(VT_EMPTY) after Pause", start_at(agg, pd, -1));
    events_row("direct source events after restart", agg);
    for (usize i = 0; i < st.size(); ++i) events_row(fmt("direct stream %zu events after restart", i), st[i]);
    row("direct Start(VT_I8 0.5 s) seek", start_at(agg, pd, 5000000));
    events_row("direct source events after seek", agg);
    for (usize i = 0; i < st.size(); ++i) events_row(fmt("direct stream %zu events after seek", i), st[i]);
    row("direct Stop", call_slot(agg, SrcStop, {}));
    events_row("direct source events after Stop", agg);
    for (usize i = 0; i < st.size(); ++i) {
        events_row(fmt("direct stream %zu events after Stop", i), st[i]);
        row(fmt("direct stream %zu RequestSample after Stop", i), call_slot(st[i], StRequest, {0}));
    }
    (void)call_slot(pd, PdDeselect, {1});
    row("direct Start(stream 1 deselected)", start_at(agg, pd, -1));
    events_row("direct source events after partial Start", agg);
    (void)call_slot(agg, SrcStop, {});
    events_row("direct source events after second Stop", agg);
    row("direct Shutdown", call_slot(agg, SrcShutdown, {}));
    for (usize i = 0; i < st.size(); ++i) {
        u32 eh = 0;
        const GuestAddr ev = out_call(st[i], GenGetEvent, {1}, &eh);
        row(fmt("direct stream %zu GetEvent after Shutdown", i), eh);
        rel(ev);
        const GuestAddr back = out_call(st[i], StGetSource, {}, &eh);
        row(fmt("direct stream %zu GetMediaSource after Shutdown", i), eh);
        rel(back);
        row(fmt("direct stream %zu RequestSample after Shutdown", i), call_slot(st[i], StRequest, {0}));
    }
    {
        const GuestAddr p2 = out_call(agg, SrcCreatePD, {}, &h);
        row("direct CreatePresentationDescriptor after Shutdown", h);
        rel(p2);
    }
    for (GuestAddr s : st) rel(s);
    rel(pd);
    rel(apd);
    rel(agg);
    rel(coll);
    shut(a);
    shut(v);
}

void MfAggregateSourceTest::fresh_rows(const std::string& tag, i64 pos, bool desel_last) {
    const GuestAddr a = source("a.m4a"), v = source("v.mp4");
    const GuestAddr coll = new_collection();
    (void)call_slot(coll, CollAdd, {a});
    (void)call_slot(coll, CollAdd, {v});
    GuestAddr agg = 0;
    std::vector<GuestAddr> st;
    GuestAddr pd = 0;
    if (create(coll, agg) == 0 && (pd = out_call(agg, SrcCreatePD, {})) != 0) {
        if (desel_last) (void)call_slot(pd, PdDeselect, {1});
        row(tag + " Start", start_at(agg, pd, pos));
        events_row(tag + " source events", agg, &st);
        for (usize i = 0; i < st.size(); ++i) events_row(fmt("%s stream %zu events", tag.c_str(), i), st[i]);
        row(tag + " Stop", call_slot(agg, SrcStop, {}));
        events_row(tag + " source events after Stop", agg);
        for (usize i = 0; i < st.size(); ++i) events_row(fmt("%s stream %zu events after Stop", tag.c_str(), i), st[i]);
        if (desel_last) {
            (void)call_slot(pd, PdSelect, {1});
            row(tag + " Start(all selected)", start_at(agg, pd, -1));
            events_row(tag + " source events after Start(all selected)", agg, &st);
        }
    }
    for (GuestAddr s : st) rel(s);
    if (agg) {
        (void)call_slot(agg, SrcShutdown, {});
        rel(agg);
    }
    rel(pd);
    rel(coll);
    shut(a);
    shut(v);
}

void MfAggregateSourceTest::member_deselected_rows() {
    const GuestAddr v = source("v.mp4");
    const GuestAddr pd = out_call(v, SrcCreatePD, {});
    (void)call_slot(pd, PdDeselect, {0});
    row("v.mp4 Start(its only stream deselected)", start_at(v, pd, -1));
    events_row("v.mp4 events after Start(its only stream deselected)", v);
    (void)call_slot(pd, PdSelect, {0});
    row("v.mp4 Start(VT_I8 0) fresh", start_at(v, pd, 0));
    events_row("v.mp4 events after Start(VT_I8 0)", v);
    rel(pd);
    shut(v);
}

TEST_P(MfAggregateSourceTest, AggregateRowsReplay) {
    const std::string sec = "Session aggregate source";
    // ---- creation
    GuestAddr agg = 0;
    (void)mf_create_aggregate_source(mgr, marshaler, 0, out_ptr());
    EXPECT_TRUE(pending_av());
    clear_pending();
    put("MFCreateAggregateSource(NULL, out): exception c0000005");
    const GuestAddr coll = new_collection();
    row("MFCreateAggregateSource(coll, NULL)", mf_create_aggregate_source(mgr, marshaler, coll, 0));
    row("MFCreateAggregateSource(empty)", create(coll, agg));
    {
        const GuestAddr t = ptype(MFMediaType_Audio, mft::MFAudioFormat_Float);
        (void)call_slot(coll, CollAdd, {t});
        row("MFCreateAggregateSource(a media type)", create(coll, agg));
        (void)call_slot(coll, CollRemoveAll, {});
        rel(t);
    }
    {
        const GuestAddr a = source("a.m4a");
        (void)call_slot(coll, CollAdd, {a});
        row("MFCreateAggregateSource(one source)", create(coll, agg));
        if (agg) {
            chars_row("aggregate of one GetCharacteristics", agg);
            const GuestAddr pd = out_call(agg, SrcCreatePD, {});
            pd_rows("aggregate of one", pd);
            rel(pd);
            GuestAddr again = 0;
            row("MFCreateAggregateSource(a member of another aggregate)", create(coll, again));
            rel(again);
            rel(agg);
            row("MFCreateAggregateSource(a member of a released aggregate)", create(coll, again));
            rel(again);
        }
        (void)call_slot(coll, CollRemoveAll, {});
        shut(a);
    }
    {
        const GuestAddr av = source("av.mp4"), a2 = source("a.m4a");
        const GuestAddr mpd = out_call(av, SrcCreatePD, {});
        pd_rows("av.mp4 member", mpd);
        rel(mpd);
        (void)call_slot(coll, CollAdd, {av});
        (void)call_slot(coll, CollAdd, {a2});
        GuestAddr agg3 = 0;
        row("MFCreateAggregateSource(av.mp4, a.m4a)", create(coll, agg3));
        if (agg3) {
            const GuestAddr p3 = out_call(agg3, SrcCreatePD, {});
            pd_rows("aggregate (av.mp4, a.m4a)", p3);
            rel(p3);
            (void)call_slot(agg3, SrcShutdown, {});
            rel(agg3);
        }
        (void)call_slot(coll, CollRemoveAll, {});
        shut(av);
        shut(a2);
    }
    direct_rows();
    fresh_rows("fresh VT_EMPTY", -1, false);
    fresh_rows("fresh VT_I8 0", 0, false);
    fresh_rows("fresh VT_I8 0.5 s", 5000000, false);
    fresh_rows("fresh stream 1 deselected", -1, true);
    member_deselected_rows();

    // ---- the aggregate of a.m4a and v.mp4 through a session
    const GuestAddr a = source("a.m4a"), v = source("v.mp4");
    (void)call_slot(coll, CollAdd, {a});
    (void)call_slot(coll, CollAdd, {v});
    chars_row("a.m4a GetCharacteristics", a);
    chars_row("v.mp4 GetCharacteristics", v);
    {
        GuestAddr p = out_call(a, SrcCreatePD, {});
        pd_rows("a.m4a member", p);
        rel(p);
        p = out_call(v, SrcCreatePD, {});
        pd_rows("v.mp4 member", p);
        rel(p);
    }
    row("MFCreateAggregateSource(a.m4a, v.mp4)", create(coll, agg));
    {
        const GuestAddr twice = new_collection(), w = source("v.mp4");
        (void)call_slot(twice, CollAdd, {w});
        (void)call_slot(twice, CollAdd, {w});
        GuestAddr agg2 = 0;
        row("MFCreateAggregateSource(the same source twice)", create(twice, agg2));
        if (agg2) {
            (void)call_slot(agg2, SrcShutdown, {});
            rel(agg2);
        }
        shut(w);
        rel(twice);
    }
    ASSERT_TRUE(agg);
    qi_rows("aggregate", agg);
    chars_row("aggregate GetCharacteristics", agg);
    {
        const GuestAddr c = alloc(4);
        (void)call_slot(coll, 3, {c});
        put(fmt("aggregate collection count after create: %u", rd32(c)));
    }
    u32 h = 0;
    Case k;
    k.src = agg;
    k.pd = out_call(agg, SrcCreatePD, {}, &h);
    row("aggregate CreatePresentationDescriptor", h);
    ASSERT_TRUE(k.pd);
    pd_rows("aggregate", k.pd);
    {
        Sess s = make_session();
        current = &s;
        build_case(k, nv12, flt);
        s.ids = {k.id};
        row("aggregate SetTopology", call_slot(s.cell, SSetTopology, {0, k.topo}));
        usize mk = s.types.size();
        row("aggregate Start", start_empty(s));
        EXPECT_TRUE(run_until(s, ms::kMESessionEnded, mk, true));
        settle(s, true);
        ss_flush(s, "aggregate", got);
        mk = s.types.size();
        row("aggregate Start(0.5 s) after end", start_i8(s, 5000000));
        EXPECT_TRUE(run_until(s, ms::kMESessionEnded, mk, true));
        settle(s, true);
        ss_flush(s, "aggregate seek", got);
        ss_close(s, "aggregate", got);
        for (const auto& r : sg_rows("aggregate", k)) got.push_back(r);
        current = nullptr;
        rel(s.cell);
    }
    row("aggregate Shutdown", call_slot(agg, SrcShutdown, {}));
    chars_row("a.m4a GetCharacteristics after aggregate Shutdown", a);
    chars_row("aggregate GetCharacteristics after Shutdown", agg);
    k.src = 0;  // shut down above
    free_case(k);
    rel(agg);
    rel(coll);
    shut(a);
    shut(v);

    // ---- the recorded rows, with the stated exceptions
    std::vector<std::string> want;
    for (std::string l : m6.section(sec)) {
        if (l.rfind("direct GetRate after SetRate(2.0)", 0) == 0 ||
            l.rfind("direct member GetRate after aggregate SetRate(2.0)", 0) == 0)
            l = l.substr(0, l.find(':')) + (l.rfind("direct member", 0) == 0 ? ": -" : ": " + std::string("?"));
        if (l.rfind("direct aggregate PD attr {", 0) == 0) continue;  // the per-instance internal object
        if (l.rfind("direct member PD attr MF_", 0) == 0) continue;   // keys: M5's source rows own them
        if (l.rfind("direct aggregate SD attr ", 0) == 0) continue;    // unnamed keys of the member's
        want.push_back(l);
    }
    for (auto& l : got)
        if (l.rfind("direct GetRate after SetRate(2.0)", 0) == 0) l = "direct GetRate after SetRate(2.0): ?";
    expect_rows(norm(want), norm(got));
}

INSTANTIATE_TEST_SUITE_P(Abi, MfAggregateSourceTest, ::testing::Values(true, false),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

// ---------------------------------------------------------------------------
// The sequencer source: "== Session sequencer", "== Session sequencer without
// update", "== Session sequencer arguments", "== Session aggregate as
// sequencer" (mf_m6_seq_sections.c sequencer_rows / seq_error_rows /
// section_aggregate_as_sequencer).
//
// Comparison rules:
//  - "== Session sequencer" (UpdateTopology(id1) before playback): the rows
//    are compared up to the first MESessionStarted, and from the
//    segment-offset start on without the grabbers' rows. In between Windows
//    cancels the segment it had prerolled before the update (recorded
//    "MF_TOPOSTATUS_STARTED_SOURCE t2" then "ENDED t2" at offset 0 with no
//    samples, "t2 audio grabber order: OnSetPresentationClock(clock),
//    OnClockStart(0),OnSetPresentationClock(NULL),..."); Vitreo plays it (the
//    cancellation of Learn "Skipping to a Segment").
//  - "sequencer t2 audio grabber order: ...,OnClockStart(<now>)": the clock's
//    time when the next segment's sink joins (fixture norm_join).
// ---------------------------------------------------------------------------

// IMFSequencerSource 3-7, IMFMediaSourceTopologyProvider 3 (mfidl.h);
// IMFAttributes GetUINT32 7, GetUnknown 17, GetCount 30, GetItemByIndex 31;
// IMFTopologyNode GetObject 34, GetNodeType 35, GetInputCount 38,
// GetOutputCount 39.
enum : u32 {
    SqAppend = 3, SqDelete = 4, SqContext = 5, SqUpdate = 6, SqUpdateFlags = 7, TpGet = 3, AGetUint32 = 7,
    AGetUnknown = 17, NGetObject = 34, NGetType = 35, NInputs = 38, NOutputs = 39,
};

class MfSequencerTest : public MfAggregateSourceTest {
protected:
    GuestAddr seq{0}, ms_{0};
    Case c1, c2;

    void rowt(const std::string& n, u32 hr, const std::string& t) { put(fmt("%s -> %08x %s", n.c_str(), hr, t.c_str())); }
    GuestAddr qi_of(GuestAddr u, const MfGuid& iid) {
        const GuestAddr o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        return mgr.runtime().query(marshaler, u, put_guid(iid), o) == 0 ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
    }
    u32 append(GuestAddr s, GuestAddr t, u32 flags, u32* id) {
        GuestAddr p = 0;
        if (id) {
            p = alloc(4);
            (void)marshaler.write_u32(p, 0xCCCCCCCCu);
        }
        const u32 h = call_slot(s, SqAppend, {t, flags, p});
        if (id) *id = rd32(p);
        return h;
    }
    std::string tag_of(GuestAddr t, const std::vector<u64>& ids) {
        if (!t) return "NULL";
        auto o = mgr.table().find_as<MfTopologyObject>(t);
        if (!o) return "other";
        for (usize i = 0; i < ids.size(); ++i)
            if (ids[i] == o->id()) return fmt("t%zu", i + 1);
        return "unnamed";
    }
    std::string object_of(GuestAddr t) {
        if (!t) return "NULL";
        if (same(t, c1.topo) == "same") return "t1";
        if (same(t, c2.topo) == "same") return "t2";
        return "copy";
    }
    /// seq_topology_rows.
    void topology_rows(const std::string& p, GuestAddr pd, const std::vector<u64>& ids) {
        const GuestAddr pid = alloc(4), pt = out_ptr();
        (void)marshaler.write_u32(pid, 0xCCCCCCCCu);
        (void)marshaler.write_ptr(pt, 0);
        u32 h = call_slot(seq, SqContext, {pd, pid, pt});
        GuestAddr t = static_cast<GuestAddr>(rd_ptr(pt));
        rowt(p + " GetPresentationContext", h, fmt("id=%u topology=%s", rd32(pid), t ? tag_of(t, ids).c_str() : "NULL"));
        rel(t);
        const GuestAddr tp = qi_of(seq, ms::IID_IMFMediaSourceTopologyProvider);
        if (!tp) return;
        t = out_call(tp, TpGet, {pd}, &h);
        rowt(p + " GetMediaSourceTopology", h, t ? tag_of(t, ids) + " object=" + object_of(t) : "NULL object=NULL");
        if (t) {
            const GuestAddr cnt = alloc(4);
            (void)call_slot(t, TGetNodeCount, {cnt});
            for (u32 i = 0; i < (rd32(cnt) & 0xFFFF); ++i) {
                const GuestAddr node = out_call(t, TGetNode, {i});
                if (!node) continue;
                const GuestAddr kind = alloc(4);
                (void)call_slot(node, NGetType, {kind});
                if (rd32(kind) == 1) {
                    u32 sh = 0;
                    const GuestAddr src = unknown_of(node, ms::MF_TOPONODE_SOURCE, kIidUnknown, &sh);
                    rowt(fmt("%s source node %u MF_TOPONODE_SOURCE", p.c_str(), i), sh, src ? same(src, seq) : "NULL");
                    rel(src);
                }
                rel(node);
            }
        }
        rel(t);
        rel(tp);
    }
    GuestAddr unknown_of(GuestAddr attrs, const MfGuid& key, const MfGuid& iid, u32* hr = nullptr) {
        const GuestAddr o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        const u32 h = call_slot(attrs, AGetUnknown, {put_guid(key), put_guid(iid), o});
        if (hr) *hr = h;
        return h == 0 ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
    }
    static std::string key_name(const MfGuid& k) {
        if (k == ms::MF_TOPONODE_SOURCE) return "MF_TOPONODE_SOURCE";
        if (k == ms::MF_TOPONODE_PRESENTATION_DESCRIPTOR) return "MF_TOPONODE_PRESENTATION_DESCRIPTOR";
        if (k == ms::MF_TOPONODE_STREAM_DESCRIPTOR) return "MF_TOPONODE_STREAM_DESCRIPTOR";
        if (k == ms::MF_TOPONODE_SEQUENCE_ELEMENTID) return "MF_TOPONODE_SEQUENCE_ELEMENTID";
        if (k == ms::MF_TOPONODE_MEDIASTART) return "MF_TOPONODE_MEDIASTART";
        if (k == ms::MF_TOPONODE_STREAMID) return "MF_TOPONODE_STREAMID";
        return guid_text(k);
    }
    /// seq_topo_dump.
    void topo_dump(const std::string& p, GuestAddr t, GuestAddr member, GuestAddr agg) {
        if (!t) {
            put(p + ": NULL");
            return;
        }
        const GuestAddr cnt = alloc(4);
        (void)call_slot(t, TGetNodeCount, {cnt});
        const u32 n = rd32(cnt) & 0xFFFF;
        (void)call_slot(t, AGetCount, {cnt});
        put(fmt("%s: nodes=%u topology attributes=%u", p.c_str(), n, rd32(cnt)));
        for (u32 i = 0; i < n; ++i) {
            const GuestAddr node = out_call(t, TGetNode, {i});
            if (!node) continue;
            const GuestAddr v = alloc(4);
            (void)call_slot(node, NGetType, {v});
            const u32 kind = rd32(v);
            (void)call_slot(node, AGetCount, {v});
            const u32 attrs = rd32(v);
            (void)call_slot(node, NInputs, {v});
            const u32 ins = rd32(v);
            (void)call_slot(node, NOutputs, {v});
            const u32 outs = rd32(v);
            const GuestAddr src = unknown_of(node, ms::MF_TOPONODE_SOURCE, kIidUnknown);
            std::string who = "none";
            if (src) who = same(src, agg) == "same" ? "aggregate" : (member && same(src, member) == "same" ? "member" : "other");
            rel(src);
            const GuestAddr sd = unknown_of(node, ms::MF_TOPONODE_STREAM_DESCRIPTOR, mfsrc::kIidIMFStreamDescriptor);
            const u32 sid = sd ? sd_id_of(sd) : 0;
            rel(sd);
            (void)marshaler.write_u32(v, 0xCCCCCCCCu);
            (void)call_slot(node, AGetUint32, {put_guid(ms::MF_TOPONODE_SEQUENCE_ELEMENTID), v});
            const u32 el = rd32(v);
            const GuestAddr po = out_ptr();
            (void)marshaler.write_ptr(po, 0);
            const u32 ho = call_slot(node, NGetObject, {po});
            const GuestAddr obj = static_cast<GuestAddr>(rd_ptr(po));
            put(fmt("%s node %u: type=%u attributes=%u inputs=%u outputs=%u source=%s sd=%u element=%08x object=%08x %s",
                    p.c_str(), i, kind, attrs, ins, outs, who.c_str(), sid, el, ho, obj ? "set" : "NULL"));
            rel(obj);
            for (u32 k = 0; k < attrs; ++k) {
                const GuestAddr kg = alloc(16), pv = alloc(24);
                fill(pv, 24, 0);
                if (call_slot(node, AGetByIndex, {k, kg, pv}) != 0) continue;
                MfGuid key{};
                (void)MfAttributeStore::read_guid(marshaler, kg, key);
                const u16 vt = marshaler.read_u16(pv).value_or(0);
                std::string val;
                if (vt == 19) val = fmt("u32=%u", rd32(pv + 8));
                else if (vt == 21) {
                    const u64 x = marshaler.read_u64(pv + 8).value_or(0);
                    val = fmt("u64=%u,%u", static_cast<u32>(x >> 32), static_cast<u32>(x));
                } else if (vt == 13) {
                    rel(static_cast<GuestAddr>(rd_ptr(pv + 8)));
                }
                put(fmt("%s node %u key: %s vt=%u %s", p.c_str(), i, key_name(key).c_str(), vt, val.c_str()));
            }
            rel(node);
        }
    }
    /// The answer to MENewPresentation (seq_on_new_presentation).
    void answer_new_presentations(const std::vector<u64>& ids) {
        on_new_presentation = [this, ids](Sess& s, GuestAddr pd) {
            const GuestAddr pid = alloc(4), pctx = out_ptr();
            (void)marshaler.write_u32(pid, 0xCCCCCCCCu);
            (void)marshaler.write_ptr(pctx, 0);
            const u32 h1 = call_slot(seq, SqContext, {pd, pid, pctx});
            rel(static_cast<GuestAddr>(rd_ptr(pctx)));
            u32 h2 = 0x80004005u, h3 = 0x80004005u;
            const GuestAddr tp = qi_of(seq, ms::IID_IMFMediaSourceTopologyProvider);
            GuestAddr t = tp ? out_call(tp, TpGet, {pd}, &h2) : 0;
            std::string sds;
            const GuestAddr cnt = alloc(4);
            (void)call_slot(pd, PdCount, {cnt});
            for (u32 i = 0; i < rd32(cnt); ++i) {
                const GuestAddr ps = alloc(4), psd = out_ptr();
                (void)marshaler.write_u32(ps, 0);
                (void)call_slot(pd, PdByIndex, {i, ps, psd});
                const GuestAddr sd = static_cast<GuestAddr>(rd_ptr(psd));
                sds += fmt(" sd%u=%u%s", i, sd ? sd_id_of(sd) : 0u, rd32(ps) ? "" : "(off)");
                rel(sd);
            }
            if (t) h3 = call_slot(s.cell, SSetTopology, {0, t});
            const std::string r = sds + fmt(" context=%08x id=%u GetMediaSourceTopology=%08x %s object=%s SetTopology=%08x", h1,
                                            rd32(pid), h2, t ? tag_of(t, ids).c_str() : "NULL", object_of(t).c_str(), h3);
            rel(t);
            rel(tp);
            return r;
        };
    }
    u32 start_offset(Sess& s, GuestAddr pv) { return call_slot(s.cell, SStart, {put_guid(ms::MF_TIME_FORMAT_SEGMENT_OFFSET), pv}); }
    void steps(int n) {
        for (int i = 0; i < n; ++i) step();
    }

    void sequencer_rows(bool update);
    void skip_rows(bool next, const std::vector<std::string>& want);
    void argument_rows();
    void aggregate_rows();
};

void MfSequencerTest::sequencer_rows(bool update) {
    {
        put(fmt("MFCreateSequencerSource(NULL, NULL) -> %08x", mf_create_sequencer_source(mgr, marshaler, 0, 0)));
        const GuestAddr o = out_ptr();
        const GuestAddr junk = ptype(MFMediaType_Audio, mft::MFAudioFormat_Float);
        u32 h = mf_create_sequencer_source(mgr, marshaler, junk, o);
        put(fmt("MFCreateSequencerSource(reserved non-NULL) -> %08x", h));
        if (h == 0) rel(static_cast<GuestAddr>(rd_ptr(o)));
        rel(junk);
        h = mf_create_sequencer_source(mgr, marshaler, 0, o);
        put(fmt("MFCreateSequencerSource -> %08x", h));
        ASSERT_EQ(h, 0u);
        seq = static_cast<GuestAddr>(rd_ptr(o));
    }
    qi_rows("sequencer", seq);
    ms_ = qi_of(seq, mfsrc::kIidIMFMediaSource);
    ASSERT_TRUE(ms_);
    chars_row("sequencer GetCharacteristics empty", ms_);
    {
        u32 h = 0;
        const GuestAddr pd = out_call(ms_, SrcCreatePD, {}, &h);
        put(fmt("sequencer CreatePresentationDescriptor empty -> %08x", h));
        rel(pd);
    }
    put(fmt("sequencer AppendTopology(NULL) -> %08x", append(seq, 0, 0, nullptr)));
    c1 = open_case("a.m4a", nv12, flt);
    c2 = open_case("a.m4a", nv12, flt);
    u32 id1 = 0, id2 = 0, id3 = 0;
    u32 h = append(seq, c1.topo, 0, &id1);
    rowt("sequencer AppendTopology(t1, 0)", h, fmt("id=%u", id1));
    h = append(seq, c2.topo, ms::kSequencerTopologyFlags_Last, &id2);
    rowt("sequencer AppendTopology(t2, Last)", h, fmt("id=%u", id2));
    {
        Case c3 = open_case("a.m4a", nv12, flt);
        h = append(seq, c3.topo, 0, &id3);
        rowt("sequencer AppendTopology(t3) after Last", h, fmt("id=%u", id3));
        if (h == 0) put(fmt("sequencer DeleteTopology(t3) -> %08x", call_slot(seq, SqDelete, {id3})));
        free_case(c3);
    }
    put(fmt("sequencer DeleteTopology(12345) -> %08x", call_slot(seq, SqDelete, {12345})));
    if (update) {
        put(fmt("sequencer UpdateTopology(id1, t1) -> %08x", call_slot(seq, SqUpdate, {id1, c1.topo})));
        put(fmt("sequencer UpdateTopologyFlags(id1, 0) -> %08x", call_slot(seq, SqUpdateFlags, {id1, 0})));
    }
    chars_row("sequencer GetCharacteristics with topologies", ms_);
    const GuestAddr off = alloc(24);
    fill(off, 24, 0);
    h = mf_create_sequencer_segment_offset(mgr, marshaler, id2, 5000000, off);
    rowt("MFCreateSequencerSegmentOffset(id2, 0.5 s)", h, vt_text(marshaler.read_u16(off).value_or(0)));
    {
        const GuestAddr unk = static_cast<GuestAddr>(rd_ptr(off + 8));
        const GuestAddr at = qi_of(unk, mfsrc::kIidIMFAttributes);
        put(std::string("segment offset object QI IMFAttributes: ") + (at ? "yes" : "no"));
        rel(at);
    }
    put(fmt("MFCreateSequencerSegmentOffset(NULL) -> %08x", mf_create_sequencer_segment_offset(mgr, marshaler, id2, 0, 0)));
    const std::vector<u64> ids = {c1.id, c2.id};
    const GuestAddr pd = out_call(ms_, SrcCreatePD, {}, &h);
    put(fmt("sequencer CreatePresentationDescriptor -> %08x", h));
    ASSERT_TRUE(pd);
    pd_rows("sequencer", pd);
    topology_rows("sequencer first", pd, ids);
    const GuestAddr tp = qi_of(seq, ms::IID_IMFMediaSourceTopologyProvider);
    const GuestAddr first = out_call(tp, TpGet, {pd});
    {
        Sess s = make_session();
        current = &s;
        s.ids = ids;
        answer_new_presentations(ids);
        put("sequencer first topology: " + tag_of(first, ids));
        put(fmt("sequencer SetTopology(first) -> %08x", call_slot(s.cell, SSetTopology, {0, first})));
        usize mk = s.types.size();
        put(fmt("sequencer Start -> %08x", start_empty(s)));
        EXPECT_TRUE(run_until(s, ms::kMESessionEnded, mk, true));
        settle(s, true);
        ss_flush(s, "sequencer", got);
        mk = s.types.size();
        h = start_offset(s, off);
        put(fmt("sequencer Start(SEGMENT_OFFSET id2 0.5 s) -> %08x", h));
        if (h == 0) {
            EXPECT_TRUE(run_until(s, ms::kMESessionStarted, mk, true));
            if (update) {
                steps(25);
                put(fmt("sequencer DeleteTopology(id2) while playing -> %08x", call_slot(seq, SqDelete, {id2})));
                steps(15);
            } else {
                EXPECT_TRUE(run_until(s, ms::kMESessionEnded, mk, true));
                settle(s, true);
            }
            put(fmt("sequencer Stop -> %08x", call_slot(s.cell, SStop, {})));
            settle(s, true);
        }
        ss_flush(s, "sequencer offset", got);
        ss_close(s, "sequencer", got);
        on_new_presentation = nullptr;
        current = nullptr;
        rel(s.cell);
    }
    rel(first);
    rel(tp);
    rel(pd);
    rel(static_cast<GuestAddr>(rd_ptr(off + 8)));
    for (const auto& r : sg_rows("sequencer t1", c1)) got.push_back(r);
    for (const auto& r : sg_rows("sequencer t2", c2)) got.push_back(r);
    put(fmt("sequencer Shutdown -> %08x", call_slot(ms_, SrcShutdown, {})));
    chars_row("sequencer GetCharacteristics after Shutdown", ms_);
    chars_row("t1 source GetCharacteristics after sequencer Shutdown", c1.src);
    free_case(c1);
    free_case(c2);
    rel(ms_);
    rel(seq);
}

TEST_P(MfSequencerTest, SequencerWithoutUpdateRowsReplay) {
    sequencer_rows(false);
    std::vector<std::string> want;
    for (std::string l : m6.section("Session sequencer without update")) {
        want.push_back(l);
    }
    expect_rows(norm(want), norm(got));
}

TEST_P(MfSequencerTest, SequencerWithUpdateRowsReplay) {
    // The whole section: the update pending at the first Start cancels the
    // started t1 and the t2 preroll (MESessionStarted, then their ends with
    // nothing played), then the updated t1 and t2 play.
    sequencer_rows(true);
    // Not ordered on Windows: the rows from the cancelled preroll's
    // STARTED_SOURCE t2 to the updated t1's switch (x64 "ENDED t2,
    // MEEndOfPresentationSegment, MESessionTopologySet t1"; x86
    // "MESessionTopologySet t1, MEEndOfPresentationSegment, ENDED t2") are
    // compared as a set. Pinned: the grabbers' order rows (the clock-start
    // values the cancelled and the updated t1 sinks see) are not compared;
    // t2's count row is compared by its first sample (how long the offset
    // start played before DeleteTopology is wall time).
    auto fix = [](const std::vector<std::string>& v, bool recorded) {
        std::vector<std::string> out;
        bool in = false, done = false;
        usize from = 0;
        for (std::string l : v) {
            if (l.find(" audio grabber order:") != std::string::npos) continue;
            if (l.rfind("sequencer t2 audio grabber:", 0) == 0) l = l.substr(l.find(" first="), l.find(" last=") - l.find(" first="));
            if (!done && !in && l == "sequencer event MESessionTopologyStatus -> 00000000 MF_TOPOSTATUS_STARTED_SOURCE t2") {
                in = true;
                from = out.size() + 1;
            } else if (in && l.rfind("sequencer event MESessionNotifyPresentationTime", 0) == 0) {
                std::sort(out.begin() + static_cast<std::ptrdiff_t>(from), out.end());
                in = false;
                done = true;
            }
            out.push_back(l);
        }
        return out;
    };
    expect_rows(norm(fix(m6.section("Session sequencer"), true)), norm(fix(got, false)));
}

void MfSequencerTest::argument_rows() {
    const GuestAddr o = out_ptr();
    ASSERT_EQ(mf_create_sequencer_source(mgr, marshaler, 0, o), 0u);
    seq = static_cast<GuestAddr>(rd_ptr(o));
    // The probe's topology here has output nodes without objects (no partial types).
    Case c;
    {
        Opened op = open("a.m4a");
        c.src = op.cell;
        c.pd = out_call(c.src, SrcCreatePD, {});
        const GuestAddr to = out_ptr();
        EXPECT_EQ(mf_create_topology(mgr, marshaler, to), S_OK_HR);
        c.topo = static_cast<GuestAddr>(rd_ptr(to));
        c.id = mgr.table().find_as<MfTopologyObject>(c.topo)->id();
        const GuestAddr ps = alloc(4), psd = out_ptr();
        (void)call_slot(c.pd, PdByIndex, {0, ps, psd});
        const GuestAddr sd = static_cast<GuestAddr>(rd_ptr(psd));
        EXPECT_EQ(mf_create_topology_node(mgr, marshaler, 1, to), S_OK_HR);
        const GuestAddr sn = static_cast<GuestAddr>(rd_ptr(to));
        (void)call_slot(sn, AttrSetUnknown, {put_guid(ms::MF_TOPONODE_SOURCE), c.src});
        (void)call_slot(sn, AttrSetUnknown, {put_guid(ms::MF_TOPONODE_PRESENTATION_DESCRIPTOR), c.pd});
        (void)call_slot(sn, AttrSetUnknown, {put_guid(ms::MF_TOPONODE_STREAM_DESCRIPTOR), sd});
        EXPECT_EQ(mf_create_topology_node(mgr, marshaler, 0, to), S_OK_HR);
        const GuestAddr on = static_cast<GuestAddr>(rd_ptr(to));
        (void)call_slot(on, NSetObject, {0});
        (void)call_slot(c.topo, TAddNode, {sn});
        (void)call_slot(c.topo, TAddNode, {on});
        (void)call_slot(sn, NConnect, {0, on, 0});
        rel(sn);
        rel(on);
        rel(sd);
    }
    c1 = c;
    const std::vector<u64> ids = {c.id};
    u32 id1 = 0, idn = 0;
    u32 h = append(seq, c.topo, 0, &id1);
    rowt("args AppendTopology(t1, 0)", h, fmt("id=%u", id1));
    put(fmt("args AppendTopology(t1, 0, NULL id) -> %08x", append(seq, c.topo, 0, nullptr)));
    put(fmt("args UpdateTopology(12345, t1) -> %08x", call_slot(seq, SqUpdate, {12345, c.topo})));
    put(fmt("args UpdateTopologyFlags(12345, 0) -> %08x", call_slot(seq, SqUpdateFlags, {12345, 0})));
    put(fmt("args UpdateTopologyFlags(id1, 0xF0) -> %08x", call_slot(seq, SqUpdateFlags, {id1, 0xF0})));
    const GuestAddr foreign = out_call(c.src, SrcCreatePD, {});
    {
        const GuestAddr pid = alloc(4), pt = out_ptr();
        (void)marshaler.write_u32(pid, 0xCCCCCCCCu);
        (void)marshaler.write_ptr(pt, 0);
        h = call_slot(seq, SqContext, {foreign, pid, pt});
        rowt("args GetPresentationContext(foreign pd)", h, fmt("id=%08x topology=%s", rd32(pid), rd_ptr(pt) ? "set" : "NULL"));
        rel(static_cast<GuestAddr>(rd_ptr(pt)));
        (void)marshaler.write_u32(pid, 0xCCCCCCCCu);
        h = call_slot(seq, SqContext, {foreign, pid, 0});
        rowt("args GetPresentationContext(foreign pd, NULL topology)", h, fmt("id=%08x", rd32(pid)));
        put(fmt("args GetPresentationContext(NULL pd) -> %08x", call_slot(seq, SqContext, {0, pid, pt})));
    }
    {
        const GuestAddr tp = qi_of(seq, ms::IID_IMFMediaSourceTopologyProvider);
        const GuestAddr t = out_call(tp, TpGet, {foreign}, &h);
        rowt("args GetMediaSourceTopology(foreign pd)", h, t ? "set" : "NULL");
        rel(t);
        (void)out_call(tp, TpGet, {0}, &h);
        put(fmt("args GetMediaSourceTopology(NULL pd) -> %08x", h));
        rel(tp);
    }
    rel(foreign);
    h = append(seq, c.topo, 0, &idn);
    rowt("args AppendTopology(t1, 0) again", h, fmt("id=%u", idn));
    ms_ = qi_of(seq, mfsrc::kIidIMFMediaSource);
    GuestAddr pd = out_call(ms_, SrcCreatePD, {}, &h);
    put(fmt("args CreatePresentationDescriptor -> %08x", h));
    if (pd) {
        pd_rows("args", pd);
        topology_rows("args first", pd, ids);
        const GuestAddr pt = out_ptr();
        (void)marshaler.write_ptr(pt, 0);
        (void)call_slot(seq, SqContext, {pd, 0, pt});
        topo_dump("args context topology", static_cast<GuestAddr>(rd_ptr(pt)), c.src, ms_);
        rel(static_cast<GuestAddr>(rd_ptr(pt)));
        const GuestAddr tp = qi_of(seq, ms::IID_IMFMediaSourceTopologyProvider);
        const GuestAddr t = out_call(tp, TpGet, {pd});
        topo_dump("args source topology", t, c.src, ms_);
        rel(t);
        rel(tp);
        rel(pd);
    }
    put(fmt("args DeleteTopology(id1) -> %08x", call_slot(seq, SqDelete, {id1})));
    put(fmt("args DeleteTopology(id1) again -> %08x", call_slot(seq, SqDelete, {id1})));
    pd = out_call(ms_, SrcCreatePD, {}, &h);
    put(fmt("args CreatePresentationDescriptor after delete -> %08x", h));
    if (pd) {
        pd_rows("args after delete", pd);
        topology_rows("args after delete first", pd, ids);
        rel(pd);
    }
    put(fmt("args UpdateTopology(id3, NULL) -> %08x", call_slot(seq, SqUpdate, {idn, 0})));
    put(fmt("args Shutdown -> %08x", call_slot(ms_, SrcShutdown, {})));
    c1 = Case{};
    free_case(c);
    rel(ms_);
    rel(seq);
}

TEST_P(MfSequencerTest, ArgumentRowsReplay) {
    argument_rows();
    expect_rows(m6.section("Session sequencer arguments"), got);
}

void MfSequencerTest::aggregate_rows() {
    const GuestAddr a = source("a.m4a");
    const GuestAddr coll = new_collection();
    (void)call_slot(coll, CollAdd, {a});
    GuestAddr agg = 0;
    put(fmt("MFCreateAggregateSource(a.m4a) -> %08x", create(coll, agg)));
    ASSERT_TRUE(agg);
    seq = qi_of(agg, ms::IID_IMFSequencerSource);
    const GuestAddr tp = qi_of(agg, ms::IID_IMFMediaSourceTopologyProvider);
    const GuestAddr pd = out_call(agg, SrcCreatePD, {});
    u32 h = 0;
    {
        const GuestAddr pid = alloc(4), pt = out_ptr();
        (void)marshaler.write_u32(pid, 0xCCCCCCCCu);
        (void)marshaler.write_ptr(pt, 0);
        h = call_slot(seq, SqContext, {pd, pid, pt});
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(pt));
        rowt("aggregate GetPresentationContext(own pd)", h, fmt("id=%08x topology=%s", rd32(pid), t ? "set" : "NULL"));
        topo_dump("aggregate context topology", t, a, agg);
        rel(t);
    }
    {
        const GuestAddr t = out_call(tp, TpGet, {pd}, &h);
        rowt("aggregate GetMediaSourceTopology(own pd)", h, t ? "set" : "NULL");
        topo_dump("aggregate source topology", t, a, agg);
        rel(t);
    }
    put(fmt("aggregate DeleteTopology(0) -> %08x", call_slot(seq, SqDelete, {0})));
    put(fmt("aggregate DeleteTopology(1) -> %08x", call_slot(seq, SqDelete, {1})));
    put(fmt("aggregate UpdateTopologyFlags(0, 0) -> %08x", call_slot(seq, SqUpdateFlags, {0, 0})));
    {
        Case c = open_case("a.m4a", nv12, flt);
        u32 id = 0;
        h = append(seq, c.topo, 0, &id);
        rowt("aggregate AppendTopology(t1)", h, fmt("id=%u", id));
        const GuestAddr p2 = out_call(agg, SrcCreatePD, {}, &h);
        put(fmt("aggregate CreatePresentationDescriptor after append -> %08x", h));
        if (p2) pd_rows("aggregate after append", p2);
        rel(p2);
        free_case(c);
    }
    put(fmt("aggregate Shutdown -> %08x", call_slot(agg, SrcShutdown, {})));
    rel(pd);
    rel(tp);
    rel(seq);
    rel(agg);
    rel(coll);
    shut(a);
    {
        const GuestAddr o = out_ptr();
        ASSERT_EQ(mf_create_sequencer_source(mgr, marshaler, 0, o), 0u);
        seq = static_cast<GuestAddr>(rd_ptr(o));
        ms_ = qi_of(seq, mfsrc::kIidIMFMediaSource);
        const GuestAddr pv = alloc(24);
        fill(pv, 24, 0);
        put(fmt("empty sequencer Start(NULL pd, VT_EMPTY) -> %08x", call_slot(ms_, SrcStart, {0, put_guid(MfGuid{}), pv})));
        Case c = open_case("av.mp4", nv12, flt);
        u32 id = 0;
        h = append(seq, c.topo, ms::kSequencerTopologyFlags_Last, &id);
        rowt("av sequencer AppendTopology(av.mp4)", h, fmt("id=%u", id));
        const GuestAddr p2 = out_call(ms_, SrcCreatePD, {}, &h);
        put(fmt("av sequencer CreatePresentationDescriptor -> %08x", h));
        if (p2) pd_rows("av sequencer", p2);
        rel(p2);
        put(fmt("av sequencer Shutdown -> %08x", call_slot(ms_, SrcShutdown, {})));
        free_case(c);
        rel(ms_);
        rel(seq);
    }
}

TEST_P(MfSequencerTest, AggregateAsSequencerRowsReplay) {
    aggregate_rows();
    expect_rows(m6.section("Session aggregate as sequencer"), got);
}

TEST_P(MfSequencerTest, SegmentOffsetVariant) {
    // Learn MFCreateSequencerSegmentOffset: VT_UNKNOWN holding the segment id
    // and offset; recorded "MFCreateSequencerSegmentOffset(NULL) -> 80004003",
    // "segment offset object QI IMFAttributes: no".
    const GuestAddr pv = alloc(24);
    fill(pv, 24, 0);
    ASSERT_EQ(mf_create_sequencer_segment_offset(mgr, marshaler, 7, 1234, pv), 0u);
    EXPECT_EQ(marshaler.read_u16(pv).value_or(0), 13u);
    const GuestAddr unk = static_cast<GuestAddr>(rd_ptr(pv + 8));
    auto off = mgr.table().find_as<MfSegmentOffsetObject>(unk);
    ASSERT_TRUE(off);
    EXPECT_EQ(off->id(), 7u);
    EXPECT_EQ(off->offset(), 1234);
    EXPECT_EQ(qi_of(unk, mfsrc::kIidIMFAttributes), 0u);
    EXPECT_EQ(mf_create_sequencer_segment_offset(mgr, marshaler, 7, 0, 0), 0x80004003u);
    rel(unk);
}

/// mf_m6_seq_skip_sections.c skip_rows: three segments; a SEGMENT_OFFSET
/// Start into another segment while t1 plays ("skip next": t2, the segment
/// the sequencer prerolled; "skip far": t3), then back to t1 at 0.2 s. Each
/// phase runs until it has as many session events as the recorded phase (the
/// recording's settle times are wall time; a phase's events are not).
void MfSequencerTest::skip_rows(bool next, const std::vector<std::string>& want) {
    const std::string tag = next ? "skip next" : "skip far";
    // The events of phase @p p: its rows up to the next call row (the
    // session's Close events reuse the first phase's prefix).
    auto phase_events = [&](const std::string& p) {
        usize n = 0;
        bool in = false;
        for (const auto& l : want) {
            if (l.rfind(p + " event ", 0) == 0) {
                in = true;
                ++n;
            } else if (in && l.find(" event ") == std::string::npos) {
                break;
            }
        }
        return n;
    };
    const GuestAddr o = out_ptr();
    ASSERT_EQ(mf_create_sequencer_source(mgr, marshaler, 0, o), 0u);
    seq = static_cast<GuestAddr>(rd_ptr(o));
    Case c[3];
    u32 id[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i) {
        c[i] = open_case("a.m4a", nv12, flt);
        const u32 h = append(seq, c[i].topo, i == 2 ? ms::kSequencerTopologyFlags_Last : 0, &id[i]);
        rowt(fmt("%s AppendTopology(t%d)", tag.c_str(), i + 1), h, fmt("id=%u", id[i]));
    }
    ms_ = qi_of(seq, mfsrc::kIidIMFMediaSource);
    ASSERT_TRUE(ms_);
    const GuestAddr off = alloc(24), back = alloc(24);
    fill(off, 24, 0);
    fill(back, 24, 0);
    put(fmt("%s MFCreateSequencerSegmentOffset(target, 0.5 s) -> %08x", tag.c_str(),
            mf_create_sequencer_segment_offset(mgr, marshaler, next ? id[1] : id[2], 5000000, off)));
    put(fmt("%s MFCreateSequencerSegmentOffset(id1, 0.2 s) -> %08x", tag.c_str(),
            mf_create_sequencer_segment_offset(mgr, marshaler, id[0], 2000000, back)));
    const std::vector<u64> ids = {c[0].id, c[1].id, c[2].id};
    u32 h = 0;
    const GuestAddr pd = out_call(ms_, SrcCreatePD, {}, &h);
    const GuestAddr tp = qi_of(seq, ms::IID_IMFMediaSourceTopologyProvider);
    const GuestAddr first = out_call(tp, TpGet, {pd});
    {
        Sess s = make_session();
        current = &s;
        s.ids = ids;
        answer_new_presentations(ids);
        auto run_phase = [&](const std::string& p, usize mk) {
            const usize want_n = phase_events(p);
            for (int i = 0; i < 4000 && s.types.size() - mk < want_n; ++i) {
                drain(s, true);
                if (s.types.size() - mk >= want_n) break;
                step();
            }
            drain(s, true);
            // Events past the recorded phase are the ones Windows gave after
            // the next call (wall time: the probe's Stop came between t1's
            // MEEndOfPresentationSegment and its MF_TOPOSTATUS_ENDED).
            std::vector<std::string> rows;
            ss_flush(s, p, rows);
            if (rows.size() > want_n) rows.resize(want_n);
            for (auto& r : rows) got.push_back(r);
        };
        put(fmt("%s SetTopology(first) -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, first})));
        usize mk = s.types.size();
        put(fmt("%s Start -> %08x", tag.c_str(), start_empty(s)));
        EXPECT_TRUE(run_until(s, ms::kMESessionStarted, mk, true));
        run_phase(tag, mk);
        mk = s.types.size();
        h = start_offset(s, off);
        put(fmt("%s Start(SEGMENT_OFFSET target 0.5 s) while t1 plays -> %08x", tag.c_str(), h));
        run_phase(tag + " skip1", mk);
        if (!next) {
            // The preroll the skip cancelled rendered nothing (recorded "skip
            // far t2 audio grabber: samples=0"; counted here, before skip2
            // prerolls t2 again).
            for (auto& br : c[1].b) {
                std::lock_guard<std::mutex> lock(br.g->mu);
                EXPECT_EQ(br.g->sample_args.size(), 0u) << "cancelled preroll got samples";
            }
        }
        mk = s.types.size();
        h = start_offset(s, back);
        put(fmt("%s Start(SEGMENT_OFFSET id1 0.2 s) while the target plays -> %08x", tag.c_str(), h));
        run_phase(tag + " skip2", mk);
        mk = s.types.size();
        put(fmt("%s Stop -> %08x", tag.c_str(), call_slot(s.cell, SStop, {})));
        EXPECT_TRUE(run_until(s, ms::kMESessionStopped, mk, true));
        settle(s, true);
        {
            // The segment switches still under way when the Stop arrived
            // (the same race) are not the Stop's: its rows are its own
            // capabilities change and MESessionStopped.
            std::vector<std::string> rows;
            ss_flush(s, tag + " stop", rows);
            for (auto& r : rows)
                if (r.find(" MESessionCapabilitiesChanged ") != std::string::npos || r.find(" MESessionStopped ") != std::string::npos)
                    got.push_back(r);
        }
        ss_close(s, tag, got);
        on_new_presentation = nullptr;
        current = nullptr;
        rel(s.cell);
    }
    rel(first);
    rel(tp);
    rel(pd);
    rel(static_cast<GuestAddr>(rd_ptr(off + 8)));
    rel(static_cast<GuestAddr>(rd_ptr(back + 8)));
    for (int i = 0; i < 3; ++i)
        for (const auto& r : sg_rows(fmt("%s t%d", tag.c_str(), i + 1), c[i])) got.push_back(r);
    (void)call_slot(ms_, SrcShutdown, {});
    for (auto& k : c) free_case(k);
    rel(ms_);
    rel(seq);
    ms_ = seq = 0;
}

TEST_P(MfSequencerTest, SkipWhilePlayingRowsReplay) {
    const auto want = m6.section("Session sequencer skip");
    skip_rows(true, want);
    skip_rows(false, want);
    // The grabber rows that depend on how long a segment played before the
    // next call (wall time on Windows; the x64 and x86 recordings differ) are
    // not compared. Compared: the far target's, which played to its end
    // inside skip1 (its MESessionEnded is in the phase); the cancelled
    // preroll's (skip_rows, at the end of skip1); the next target's first
    // sample is the skip's offset (trimmed, as a seek).
    auto keep = [](const std::vector<std::string>& v) {
        std::vector<std::string> out;
        for (const auto& l : v) {
            if (l.find(" audio grabber") != std::string::npos && l.rfind("skip far t3 audio grabber:", 0) != 0) continue;
            out.push_back(l);
        }
        return out;
    };
    expect_rows(norm(keep(want)), norm(keep(got)));
    bool next_t2 = false;
    for (const auto& l : got)
        if (l.rfind("skip next t2 audio grabber:", 0) == 0) {
            next_t2 = true;
            EXPECT_NE(l.find(" first=5000000 "), std::string::npos) << l;
        }
    EXPECT_TRUE(next_t2);
}

TEST_P(MfSequencerTest, ForeignTopologyRowsReplay) {
    // mf_m6_seq_skip_sections.c foreign_rows: an application IMFTopology
    // forwarding to a real one and logging the first call of each method.
    const GuestAddr o = out_ptr();
    ASSERT_EQ(mf_create_sequencer_source(mgr, marshaler, 0, o), 0u);
    seq = static_cast<GuestAddr>(rd_ptr(o));
    c1 = open_case("a.m4a", nv12, flt);
    std::vector<std::string> calls;
    auto log = [&calls](const std::string& n) {
        if (std::find(calls.begin(), calls.end(), n) == calls.end()) calls.push_back(n);
    };
    const GuestAddr fg = make_fake();
    FakeGuestObject& f = fake(fg);
    f.slots[0] = [&, fg](Marshaler& m, const u64* a, usize) -> u32 {
        MfGuid iid{};
        (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), iid);
        if (iid == kIidUnknown || iid == ms::IID_IMFTopology || iid == mfsrc::kIidIMFAttributes) {
            (void)m.write_ptr(static_cast<GuestAddr>(a[2]), fg);
            ++fake(fg).refs;
            return 0;
        }
        log("QI(" + guid_text(iid) + ")");
        (void)m.write_ptr(static_cast<GuestAddr>(a[2]), 0);
        return 0x80004002u;
    };
    const GuestAddr inner = c1.topo;
    for (u32 slot = 3; slot < MfObjectTable::slot_count(MfIface::Topology); ++slot) {
        f.slots[slot] = [&, slot, inner](Marshaler&, const u64* a, usize n) -> u32 {
            log(MfObjectTable::slot_method_name(MfIface::Topology, slot));
            std::vector<u64> rest(a + 1, a + n);
            return call_slot(inner, slot, rest);
        };
    }
    const GuestAddr pid = alloc(4);
    (void)marshaler.write_u32(pid, 0xCCCCCCCCu);
    const u32 h = call_slot(seq, SqAppend, {fg, ms::kSequencerTopologyFlags_Last, pid});
    rowt("foreign AppendTopology(Last)", h, fmt("id=%u", rd32(pid)));
    std::string text;
    for (const auto& c : calls) text += (text.empty() ? "" : ",") + c;
    put("foreign calls during AppendTopology: " + (text.empty() ? std::string("none") : text));
    put(fmt("foreign references held after AppendTopology: %d", static_cast<int>(fake(fg).refs) - 1));
    ms_ = qi_of(seq, mfsrc::kIidIMFMediaSource);
    ASSERT_TRUE(ms_);
    if (h == 0) ADD_FAILURE() << "the recorded refusal (E_NOINTERFACE) was expected";
    (void)call_slot(ms_, SrcShutdown, {});
    put(fmt("foreign references held after Shutdown: %d", static_cast<int>(fake(fg).refs) - 1));
    rel(ms_);
    rel(seq);
    free_case(c1);
    expect_rows(m6.section("Session sequencer foreign topology"), got);
}

INSTANTIATE_TEST_SUITE_P(Abi, MfSequencerTest, ::testing::Values(true, false),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

}  // namespace
