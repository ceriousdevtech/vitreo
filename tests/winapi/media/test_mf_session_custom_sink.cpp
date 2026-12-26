// A guest media sink streaming through the Media Session, replaying
// mf_m6_session_probe{64,32} "== Session custom sink streaming" (probe
// tools/oracle_probe/mf_m6_session_sections.c, session_sink_case): the calls
// the session makes on a guest IMFMediaSink / IMFStreamSink /
// IMFClockStateSink / IMFMediaSinkPreroll while v.mp4 plays into it, and the
// session's events.
//
// Comparison rules (each a recorded fact the test states):
//  - The "<phase> calls:" rows are compared on the calls that order the
//    presentation: QI(IMFMediaSinkPreroll), NotifyPreroll, ProcessSample,
//    the sink's own MEStreamSinkPrerolled, OnClock*, PlaceMarker, Flush,
//    SetPresentationClock and Shutdown. GetCharacteristics and
//    SetCurrentMediaType are left out: Windows' session asks them from its
//    own threads, so their count and place differ between the 64- and
//    32-bit runs of the same case.
//  - MESessionStreamSinkFormatChanged is compared by its count (unordered,
//    as the probe prints it).
//  - The session starts the clock at the MEStreamSinkPrerolled without
//    waiting for the sample requests still outstanding (recorded "ps preroll
//    at once": NotifyPreroll(0),post MEStreamSinkPrerolled,OnClockStart(0),
//    then the samples). Whether such a requested sample reaches the sink
//    before or after OnClockStart depends on how far the decoder is ahead
//    (Windows' had the second frame of "ps preroll" ready, Vitreo's may
//    not), so the samples between the sink's MEStreamSinkPrerolled and
//    OnClockStart are compared after it in both lists.
#include "mf_session_test_fixture.hpp"

#include "winapi/media/mfplat/mf_samples.hpp"

#include <chrono>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {
using namespace vitreo::winapi::mfsessiontest;

constexpr i64 kCurrentPosition = 0x7FFFFFFFFFFFFFFFll;  // PRESENTATION_CURRENT_POSITION (mfidl.h)
constexpr u32 kMEDIASINK_FIXED_STREAMS = 0x1, kMEDIASINK_CAN_PREROLL = 0x10;  // mfidl.h
constexpr u32 kMF_E_INVALIDMEDIATYPE = 0xC00D36B4u, kMF_E_NO_MORE_TYPES = 0xC00D36B9u,
              kMF_E_NOT_INITIALIZED = 0xC00D36B6u, kMF_E_STREAMSINKS_FIXED = 0xC00D4A3Bu,
              kMF_E_INVALIDINDEX = 0xC00D36BFu, kMF_E_INVALIDSTREAMNUMBER = 0xC00D36B3u, kMF_E_NO_CLOCK = 0xC00D3E6Fu;

class MfSessionCustomSinkTest : public MfSessionTest {
protected:
    /// The probe's SSink: one stream sink, its handler, the media sink, its
    /// clock state sink and IMFMediaSinkPreroll, each its own guest cell.
    struct ProbeSink {
        std::string tag;
        int want{0}, refill{0}, preroll{0}, prerolled_at{0}, disable_preroll{0}, fail_sample{0};
        int fail_sample2{0}, fail_marker{0};
        std::atomic<int> samples{0}, since_preroll{-1};
        GuestAddr ss{0}, th{0}, ms{0}, cs{0}, pr{0}, q{0}, list{0};
        std::atomic<GuestAddr> clock{0}, current{0};
        std::mutex mu;
        std::vector<std::string> log;
        void note(const std::string& s) {
            std::lock_guard<std::mutex> lock(mu);
            log.push_back(s);
        }
    };

    i64 arg64(Marshaler& m, const u64* a, usize i) const {
        // x64: one slot; x86: two 32-bit stack slots (low, high).
        if (m.cpu_is_64bit()) return static_cast<i64>(a[i]);
        return static_cast<i64>((a[i] & 0xFFFFFFFFull) | (a[i + 1] << 32));
    }
    void add_fake_ref(GuestAddr at) {
        std::lock_guard<std::mutex> lock(fake_mutex);
        ++fakes.at(at).refs;
    }
    void post(Marshaler& m, ProbeSink& c, u32 type, const Item& v = {}) {
        (void)mgr.events().queue_event_param(m, c.q, type, MfGuid{}, 0, v);
    }
    void requests(Marshaler& m, ProbeSink& c, int n) {
        for (int i = 0; i < n; ++i) post(m, c, ms::kMEStreamSinkRequestSample);
    }
    static std::string vt_name(u16 vt) {
        switch (vt) {
            case 0: return "VT_EMPTY";
            case 13: return "VT_UNKNOWN";
            case 20: return "VT_I8";
            default: return fmt("vt%u", vt);
        }
    }

    std::shared_ptr<ProbeSink> make_sink(const std::string& tag, int want, int refill) {
        auto c = std::make_shared<ProbeSink>();
        c->tag = tag;
        c->want = want;
        c->refill = refill;
        const GuestAddr qo = out_ptr();
        EXPECT_EQ(mgr.events().create_queue(marshaler, qo), S_OK_HR);
        c->q = static_cast<GuestAddr>(rd_ptr(qo));
        c->list = ptype(MFMediaType_Video, mft::MFVideoFormat_NV12);
        {
            auto t = mgr.table().find_as<MfMediaTypeObject>(c->list);
            t->attrs.set_u64(marshaler, MF_MT_FRAME_SIZE, (176ull << 32) | 144);
            t->attrs.set_u32(marshaler, MF_MT_INTERLACE_MODE, 2);
            t->attrs.set_u64(marshaler, MF_MT_PIXEL_ASPECT_RATIO, (1ull << 32) | 1);
        }
        c->ss = make_fake();
        c->th = make_fake();
        c->ms = make_fake();
        c->cs = make_fake();
        c->pr = make_fake();
        ProbeSink* p = c.get();
        // Two COM identities, as the probe's: the stream sink (event
        // generator, type handler) and the media sink (clock state sink,
        // preroll when CAN_PREROLL).
        const auto stream_qi = [this, p](Marshaler& m, const u64* a, usize) -> u32 {
            MfGuid iid;
            if (!MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), iid)) return E_POINTER_HR;
            GuestAddr t = 0;
            if (iid == kIID_IUnknown || iid == ms::IID_IMFStreamSink || iid == ms::IID_IMFMediaEventGenerator) t = p->ss;
            else if (iid == ms::IID_IMFMediaTypeHandler) t = p->th;
            (void)m.write_ptr(static_cast<GuestAddr>(a[2]), t);
            if (!t) return E_NOINTERFACE_HR;
            add_fake_ref(t);
            return S_OK_HR;
        };
        const auto sink_qi = [this, p](Marshaler& m, const u64* a, usize) -> u32 {
            MfGuid iid;
            if (!MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), iid)) return E_POINTER_HR;
            GuestAddr t = 0;
            if (iid == kIID_IUnknown || iid == ms::IID_IMFMediaSink) t = p->ms;
            else if (iid == ms::IID_IMFClockStateSink) t = p->cs;
            else if (iid == ms::IID_IMFMediaSinkPreroll && p->preroll) {
                p->note("QI(IMFMediaSinkPreroll)");
                t = p->pr;
            }
            (void)m.write_ptr(static_cast<GuestAddr>(a[2]), t);
            if (!t) return E_NOINTERFACE_HR;
            add_fake_ref(t);
            return S_OK_HR;
        };
        fake(c->ss).slots[0] = stream_qi;
        fake(c->th).slots[0] = stream_qi;
        fake(c->ms).slots[0] = sink_qi;
        fake(c->cs).slots[0] = sink_qi;
        fake(c->pr).slots[0] = sink_qi;

        // IMFStreamSink (mfidl.h): IMFMediaEventGenerator 3-6, GetMediaSink 7,
        // GetIdentifier 8, GetMediaTypeHandler 9, ProcessSample 10,
        // PlaceMarker 11, Flush 12.
        FakeGuestObject& ss = fake(c->ss);
        for (u32 slot : {3u, 4u, 5u, 6u})
            ss.slots[slot] = [this, p, slot](Marshaler& m, const u64* a, usize k) -> u32 {
                std::vector<u64> args(a, a + k);
                args[0] = p->q;
                return call_own_cell(p->q, slot, args.data(), args.size(), m.cpu_is_64bit());
            };
        ss.slots[7] = [this, p](Marshaler& m, const u64* a, usize) -> u32 {
            if (!a[1]) return E_POINTER_HR;
            add_fake_ref(p->ms);
            return m.write_ptr(static_cast<GuestAddr>(a[1]), p->ms).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        ss.slots[8] = [](Marshaler& m, const u64* a, usize) -> u32 {
            return m.write_u32(static_cast<GuestAddr>(a[1]), 0).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        ss.slots[9] = [this, p](Marshaler& m, const u64* a, usize) -> u32 {
            if (!a[1]) return E_POINTER_HR;
            add_fake_ref(p->th);
            return m.write_ptr(static_cast<GuestAddr>(a[1]), p->th).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        ss.slots[10] = [this, p](Marshaler& m, const u64* a, usize) -> u32 {
            auto s = mgr.table().find_as<MfSampleObject>(static_cast<GuestAddr>(a[1]));
            const i64 tm = s ? s->sample_time().value_or(-1) : -1;
            const bool disc = s && s->attrs.get_u32(ms::MFSampleExtension_Discontinuity).value_or(0) != 0;
            const int n = ++p->samples;
            p->note(fmt("ProcessSample(%lld%s)", static_cast<long long>(tm), disc ? " disc" : ""));
            if ((p->fail_sample && n == p->fail_sample) || (p->fail_sample2 && n == p->fail_sample2)) {
                p->note("-> E_FAIL");
                return 0x80004005u;
            }
            if (p->refill) requests(m, *p, 1);
            int since = p->since_preroll.load();
            if (since >= 0) {
                p->since_preroll = ++since;
                if (since == p->prerolled_at) {
                    p->since_preroll = -1;
                    p->note("post MEStreamSinkPrerolled");
                    post(m, *p, ms::kMEStreamSinkPrerolled);
                }
            }
            return S_OK_HR;
        };
        ss.slots[11] = [this, p](Marshaler& m, const u64* a, usize) -> u32 {
            Item v, x;
            const bool hv = a[2] && MfAttributeStore::read_propvariant(m, static_cast<GuestAddr>(a[2]), v);
            const bool hx = a[3] && MfAttributeStore::read_propvariant(m, static_cast<GuestAddr>(a[3]), x);
            p->note(fmt("PlaceMarker(%u,%s,%s)", static_cast<u32>(a[1]), hv ? vt_name(v.vt).c_str() : "NULL",
                        hx ? vt_name(x.vt).c_str() : "NULL"));
            if (p->fail_marker) {
                p->note("-> E_FAIL");
                return 0x80004005u;
            }
            post(m, *p, ms::kMEStreamSinkMarker, hx ? x : Item{});
            return S_OK_HR;
        };
        ss.slots[12] = [p](Marshaler&, const u64*, usize) -> u32 {
            p->note("Flush");
            return S_OK_HR;
        };

        // IMFMediaTypeHandler: IsMediaTypeSupported 3 (by subtype),
        // GetMediaTypeCount 4, GetMediaTypeByIndex 5, SetCurrentMediaType 6,
        // GetCurrentMediaType 7, GetMajorType 8.
        FakeGuestObject& th = fake(c->th);
        th.slots[3] = [this, p](Marshaler& m, const u64* a, usize) -> u32 {
            if (a[2]) (void)m.write_ptr(static_cast<GuestAddr>(a[2]), 0);
            auto t = mgr.table().find_as<MfMediaTypeObject>(static_cast<GuestAddr>(a[1]));
            if (!t) return E_POINTER_HR;
            return t->attrs.get_guid(MF_MT_SUBTYPE) == mft::MFVideoFormat_NV12 ? S_OK_HR : kMF_E_INVALIDMEDIATYPE;
        };
        th.slots[4] = [](Marshaler& m, const u64* a, usize) -> u32 {
            return m.write_u32(static_cast<GuestAddr>(a[1]), 1).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        th.slots[5] = [this, p](Marshaler& m, const u64* a, usize) -> u32 {
            if (a[1] != 0) {
                (void)m.write_ptr(static_cast<GuestAddr>(a[2]), 0);
                return kMF_E_NO_MORE_TYPES;
            }
            mgr.runtime().add_ref(m, p->list);
            return m.write_ptr(static_cast<GuestAddr>(a[2]), p->list).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        th.slots[6] = [this, p](Marshaler& m, const u64* a, usize) -> u32 {
            p->note("SetCurrentMediaType");
            const GuestAddr t = static_cast<GuestAddr>(a[1]);
            if (t) mgr.runtime().add_ref(m, t);
            const GuestAddr old = p->current.exchange(t);
            if (old) (void)mgr.runtime().release(m, old);
            return S_OK_HR;
        };
        th.slots[7] = [this, p](Marshaler& m, const u64* a, usize) -> u32 {
            const GuestAddr t = p->current.load();
            (void)m.write_ptr(static_cast<GuestAddr>(a[1]), t);
            if (!t) return kMF_E_NOT_INITIALIZED;
            mgr.runtime().add_ref(m, t);
            return S_OK_HR;
        };
        th.slots[8] = [](Marshaler& m, const u64* a, usize) -> u32 {
            return MfAttributeStore::write_guid(m, static_cast<GuestAddr>(a[1]), MFMediaType_Video) ? S_OK_HR : E_POINTER_HR;
        };

        // IMFMediaSink: GetCharacteristics 3, AddStreamSink 4,
        // RemoveStreamSink 5, GetStreamSinkCount 6, GetStreamSinkByIndex 7,
        // GetStreamSinkById 8, SetPresentationClock 9, GetPresentationClock
        // 10, Shutdown 11.
        FakeGuestObject& mk = fake(c->ms);
        mk.slots[3] = [p](Marshaler& m, const u64* a, usize) -> u32 {
            p->note("GetCharacteristics");
            const u32 f = kMEDIASINK_FIXED_STREAMS | (p->preroll ? kMEDIASINK_CAN_PREROLL : 0);
            return m.write_u32(static_cast<GuestAddr>(a[1]), f).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        mk.slots[4] = [](Marshaler&, const u64*, usize) -> u32 { return kMF_E_STREAMSINKS_FIXED; };
        mk.slots[5] = [](Marshaler&, const u64*, usize) -> u32 { return kMF_E_STREAMSINKS_FIXED; };
        mk.slots[6] = [](Marshaler& m, const u64* a, usize) -> u32 {
            return m.write_u32(static_cast<GuestAddr>(a[1]), 1).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        for (u32 slot : {7u, 8u})
            mk.slots[slot] = [this, p, slot](Marshaler& m, const u64* a, usize) -> u32 {
                if (a[1] != 0) {
                    (void)m.write_ptr(static_cast<GuestAddr>(a[2]), 0);
                    return slot == 7 ? kMF_E_INVALIDINDEX : kMF_E_INVALIDSTREAMNUMBER;
                }
                add_fake_ref(p->ss);
                return m.write_ptr(static_cast<GuestAddr>(a[2]), p->ss).is_ok() ? S_OK_HR : E_POINTER_HR;
            };
        // IMFPresentationClock AddClockStateSink 11, RemoveClockStateSink 12.
        const auto unclock = [this, p](Marshaler& m) {
            const GuestAddr old = p->clock.exchange(0);
            if (!old) return;
            const u64 args[2] = {old, p->cs};
            (void)call_own_cell(old, 12, args, 2, m.cpu_is_64bit());
            (void)mgr.runtime().release(m, old);
        };
        mk.slots[9] = [this, p, unclock](Marshaler& m, const u64* a, usize) -> u32 {
            const GuestAddr clk = static_cast<GuestAddr>(a[1]);
            p->note(clk ? "SetPresentationClock(clock)" : "SetPresentationClock(NULL)");
            unclock(m);
            if (clk) {
                mgr.runtime().add_ref(m, clk);
                p->clock = clk;
                const u64 args[2] = {clk, p->cs};
                (void)call_own_cell(clk, 11, args, 2, m.cpu_is_64bit());
            }
            return S_OK_HR;
        };
        mk.slots[10] = [this, p](Marshaler& m, const u64* a, usize) -> u32 {
            const GuestAddr clk = p->clock.load();
            (void)m.write_ptr(static_cast<GuestAddr>(a[1]), clk);
            if (!clk) return kMF_E_NO_CLOCK;
            mgr.runtime().add_ref(m, clk);
            return S_OK_HR;
        };
        mk.slots[11] = [p, unclock](Marshaler& m, const u64*, usize) -> u32 {
            p->note("Shutdown");
            unclock(m);
            return S_OK_HR;
        };

        // IMFClockStateSink: OnClockStart 3, OnClockStop 4, OnClockPause 5,
        // OnClockRestart 6, OnClockSetRate 7.
        FakeGuestObject& cs = fake(c->cs);
        cs.slots[3] = [this, p](Marshaler& m, const u64* a, usize) -> u32 {
            const i64 o = arg64(m, a, m.cpu_is_64bit() ? 2 : 3);
            p->note(o == kCurrentPosition ? std::string("OnClockStart(CURRENT)")
                                          : fmt("OnClockStart(%lld)", static_cast<long long>(o)));
            requests(m, *p, p->want);
            post(m, *p, ms::kMEStreamSinkStarted);
            return S_OK_HR;
        };
        const auto simple = [this, p](const char* name, u32 type) {
            return [this, p, name, type](Marshaler& m, const u64*, usize) -> u32 {
                p->note(name);
                post(m, *p, type);
                return S_OK_HR;
            };
        };
        cs.slots[4] = simple("OnClockStop", ms::kMEStreamSinkStopped);
        cs.slots[5] = simple("OnClockPause", ms::kMEStreamSinkPaused);
        cs.slots[6] = simple("OnClockRestart", ms::kMEStreamSinkStarted);
        cs.slots[7] = simple("OnClockSetRate", ms::kMEStreamSinkRateChanged);

        // IMFMediaSinkPreroll::NotifyPreroll 3.
        fake(c->pr).slots[3] = [this, p](Marshaler& m, const u64* a, usize) -> u32 {
            const i64 at = arg64(m, a, 1);
            p->note(at == kCurrentPosition ? std::string("NotifyPreroll(CURRENT)")
                                           : fmt("NotifyPreroll(%lld)", static_cast<long long>(at)));
            p->since_preroll = 0;
            requests(m, *p, p->want);
            if (p->prerolled_at < 0) {  // at once, with the requests outstanding
                p->since_preroll = -1;
                p->note("post MEStreamSinkPrerolled");
                post(m, *p, ms::kMEStreamSinkPrerolled);
            }
            return S_OK_HR;
        };
        return c;
    }

    /// The probe's sk_flush row.
    void calls_row(ProbeSink& c, const std::string& what, std::vector<std::string>& got) {
        std::lock_guard<std::mutex> lock(c.mu);
        std::string s;
        for (const auto& l : c.log) s += (s.empty() ? "" : ",") + l;
        got.push_back(c.tag + " " + what + " calls: " + (s.empty() ? "none" : s));
        c.log.clear();
    }
    /// The calls that order the presentation (see the file comment).
    static std::string ordering_calls(const std::string& list) {
        static const char* const keep[] = {"QI(IMFMediaSinkPreroll)", "NotifyPreroll(", "ProcessSample(",
                                           "post MEStreamSinkPrerolled", "OnClock", "PlaceMarker(", "Flush",
                                           "-> E_FAIL", "SetPresentationClock(", "Shutdown"};
        std::string out, tok;
        auto take = [&](const std::string& t) {
            for (const char* k : keep)
                if (t.rfind(k, 0) == 0) {
                    out += (out.empty() ? "" : ",") + t;
                    return;
                }
        };
        for (char ch : list) {
            if (ch == ',') {
                take(tok);
                tok.clear();
            } else {
                tok += ch;
            }
        }
        take(tok);
        return out.empty() ? "none" : out;
    }
    /// Moves each OnClockStart that follows "post MEStreamSinkPrerolled"
    /// to directly after it (see the file comment).
    static std::string clock_after_preroll(const std::string& list) {
        std::vector<std::string> t;
        std::string tok;
        for (char ch : list + ",") {
            if (ch == ',') {
                t.push_back(tok);
                tok.clear();
            } else {
                tok += ch;
            }
        }
        for (usize i = 0; i < t.size(); ++i) {
            if (t[i] != "post MEStreamSinkPrerolled") continue;
            usize j = i + 1;
            while (j < t.size() && t[j].rfind("ProcessSample(", 0) == 0) ++j;
            if (j < t.size() && t[j].rfind("OnClockStart(", 0) == 0 && j > i + 1) {
                const std::string c = t[j];
                t.erase(t.begin() + static_cast<std::ptrdiff_t>(j));
                t.insert(t.begin() + static_cast<std::ptrdiff_t>(i + 1), c);
            }
        }
        std::string out;
        for (const auto& x : t) out += (out.empty() ? "" : ",") + x;
        return out;
    }
    static std::vector<std::string> normalized(std::vector<std::string> v) {
        for (auto& l : v) {
            const usize k = l.find(" calls: ");
            if (k != std::string::npos) l = l.substr(0, k + 8) + clock_after_preroll(ordering_calls(l.substr(k + 8)));
        }
        return v;
    }

    /// The probe's session_sink_case.
    void sink_case(ProbeSink& c, bool controls, std::vector<std::string>& got) {
        Sess s = make_session();
        current = &s;
        Opened o = open("v.mp4");
        ASSERT_EQ(o.hr, 0u);
        const GuestAddr src = o.cell;
        const GuestAddr pd = out_call(src, SrcCreatePD, {});
        const GuestAddr to = out_ptr();
        ASSERT_EQ(mf_create_topology(mgr, marshaler, to), S_OK_HR);
        const GuestAddr topo = static_cast<GuestAddr>(rd_ptr(to));
        const GuestAddr ps = out_ptr(), psd = out_ptr();
        ASSERT_EQ(call_slot(pd, PdByIndex, {0, ps, psd}), 0u);
        const GuestAddr sd = static_cast<GuestAddr>(rd_ptr(psd));
        const GuestAddr no = out_ptr();
        ASSERT_EQ(mf_create_topology_node(mgr, marshaler, 1, no), S_OK_HR);
        const GuestAddr sn = static_cast<GuestAddr>(rd_ptr(no));
        EXPECT_EQ(call_slot(sn, AttrSetUnknown, {put_guid(ms::MF_TOPONODE_SOURCE), src}), 0u);
        EXPECT_EQ(call_slot(sn, AttrSetUnknown, {put_guid(ms::MF_TOPONODE_PRESENTATION_DESCRIPTOR), pd}), 0u);
        EXPECT_EQ(call_slot(sn, AttrSetUnknown, {put_guid(ms::MF_TOPONODE_STREAM_DESCRIPTOR), sd}), 0u);
        ASSERT_EQ(mf_create_topology_node(mgr, marshaler, 0, no), S_OK_HR);
        const GuestAddr on = static_cast<GuestAddr>(rd_ptr(no));
        EXPECT_EQ(call_slot(on, NSetObject, {c.ss}), 0u);
        if (c.disable_preroll) {
            auto n = mgr.table().find_as<MfTopologyNodeObject>(on);
            ASSERT_TRUE(n);
            n->attrs.set_u32(marshaler, ms::MF_TOPONODE_DISABLE_PREROLL, 1);
        }
        EXPECT_EQ(call_slot(topo, TAddNode, {sn}), 0u);
        EXPECT_EQ(call_slot(topo, TAddNode, {on}), 0u);
        EXPECT_EQ(call_slot(sn, NConnect, {0, on, 0}), 0u);
        const std::string& tag = c.tag;
        got.push_back(fmt("%s SetTopology -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, topo})));
        settle(s, true, 5);
        calls_row(c, "after SetTopology", got);
        auto start = [&](const std::string& row, bool empty, i64 at) {
            const usize mk = s.types.size();
            got.push_back(fmt("%s %s -> %08x", tag.c_str(), row.c_str(), empty ? start_empty(s) : start_i8(s, at)));
            return mk;
        };
        auto wait = [&](u32 type, usize mk, const char* within) {
            for (int i = 0; i < 400; ++i) {
                drain(s, true);
                if (seen(s, type, mk)) return;
                step();
            }
            got.push_back(fmt("%s %s: not posted within %s ms", tag.c_str(), session_event_name(type), within));
        };
        usize mk = start("Start", true, 0);
        wait(ms::kMESessionStarted, mk, "5000");
        settle(s, true, 5);
        calls_row(c, "after Start", got);
        if (controls) {
            auto control = [&](const char* row, u32 h, u32 type, const char* phase) {
                const usize m2 = s.types.size();
                got.push_back(fmt("%s %s -> %08x", tag.c_str(), row, h));
                wait(type, m2, "3000");
                settle(s, true, 5);
                if (phase) calls_row(c, phase, got);
            };
            control("Pause", call_slot(s.cell, SPause, {}), ms::kMESessionPaused, "after Pause");
            mk = start("Start(VT_EMPTY) from paused", true, 0);
            wait(ms::kMESessionStarted, mk, "3000");
            settle(s, true, 5);
            calls_row(c, "after resume", got);
            mk = start("Start(VT_I8 200 ms) while running", false, 2000000);
            wait(ms::kMESessionStarted, mk, "3000");
            settle(s, true, 5);
            calls_row(c, "after seek while running", got);
            control("Pause again", call_slot(s.cell, SPause, {}), ms::kMESessionPaused, "after Pause again");
            mk = start("Start(VT_I8 400 ms)", false, 4000000);
            wait(ms::kMESessionStarted, mk, "3000");
            settle(s, true, 5);
            calls_row(c, "after seek", got);
            control("Stop", call_slot(s.cell, SStop, {}), ms::kMESessionStopped, "after Stop");
            mk = start("Start after Stop", true, 0);
            wait(ms::kMESessionStarted, mk, "3000");
            settle(s, true, 5);
        }
        // Refill until the end.
        c.refill = 1;
        requests(marshaler, c, 1);
        wait(ms::kMESessionEnded, 0, "10000");
        settle(s, true, 5);
        calls_row(c, "to the end", got);
        ss_flush(s, tag, got);
        ss_close(s, tag, got);
        calls_row(c, "after Shutdown", got);
        current = nullptr;
        rel(s.cell);
        rel(sn);
        rel(on);
        rel(sd);
        rel(topo);
        rel(pd);
        (void)call_slot(src, SrcShutdown, {});
        rel(src);
        if (auto qo = mgr.table().find_as<MfEventQueueObject>(c.q)) (void)qo->shutdown(marshaler);
        rel(c.q);
        if (const GuestAddr t = c.current.exchange(0)) rel(t);
        rel(c.list);
    }
};

TEST_P(MfSessionCustomSinkTest, StreamingRowsReplay) {
    struct Case {
        const char* tag;
        int want, refill, preroll, prerolled_at, disable, fail;
        bool controls;
        int fail2{0}, fail_marker{0};
    };
    const Case cases[] = {
        {"ps requests 4", 4, 0, 0, 0, 0, 0, false},
        {"ps requests 1", 1, 0, 0, 0, 0, 0, false},
        {"ps requests 8", 8, 0, 0, 0, 0, 0, false},
        {"ps controls", 2, 0, 0, 0, 0, 0, true},
        {"ps preroll", 2, 0, 1, 1, 0, 0, false},
        {"ps preroll 4 at 3", 4, 0, 1, 3, 0, 0, false},
        {"ps preroll controls", 2, 0, 1, 1, 0, 0, true},
        {"ps preroll at once", 2, 0, 1, -1, 0, 0, false},
        {"ps preroll disabled", 2, 0, 1, 1, 1, 0, false},
        {"ps fail sample", 3, 1, 0, 0, 0, 2, false},
        {"ps fail two samples", 3, 1, 0, 0, 0, 2, false, 4, 0},
        {"ps fail sample then marker", 3, 1, 0, 0, 0, 2, false, 0, 1},
        {"ps preroll never", 2, 0, 1, 0, 0, 0, false},
    };
    for (const Case& k : cases) {
        SCOPED_TRACE(k.tag);
        auto c = make_sink(k.tag, k.want, k.refill);
        c->preroll = k.preroll;
        c->prerolled_at = k.prerolled_at;
        c->disable_preroll = k.disable;
        c->fail_sample = k.fail;
        c->fail_sample2 = k.fail2;
        c->fail_marker = k.fail_marker;
        std::vector<std::string> got;
        sink_case(*c, k.controls, got);
        // The case's rows: those whose longest matching case tag is this one
        // ("ps preroll" is also the start of "ps preroll controls").
        std::vector<std::string> want;
        for (const auto& l : m6.section("Session custom sink streaming")) {
            usize best = 0;
            const char* owner = nullptr;
            for (const Case& o : cases) {
                const std::string t = std::string(o.tag) + " ";
                if (l.rfind(t, 0) == 0 && t.size() > best) {
                    best = t.size();
                    owner = o.tag;
                }
            }
            if (owner == k.tag) want.push_back(l);
        }
        expect_rows(normalized(want), normalized(got));
    }
}

INSTANTIATE_TEST_SUITE_P(Abi, MfSessionCustomSinkTest, ::testing::Values(true, false),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

}  // namespace
