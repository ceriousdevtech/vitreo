// The Media Session test fixture shared by test_mf_session.cpp and
// test_mf_session_sources.cpp (the probes' row formats: tools/oracle_probe/
// mf_session_probe.c, mf_m6_session_sections.c).
#pragma once

#include "mf_oracle_replay.hpp"
#include "mf_reader_harness.hpp"
#include "mf_session_harness.hpp"
#include "winapi/media/mf/mf_audio_renderer.hpp"
#include "winapi/media/mf/mf_clock.hpp"
#include "winapi/media/mf/mf_quality_manager.hpp"
#include "winapi/media/mf/mf_sample_grabber.hpp"
#include "winapi/media/mf/mf_session.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mf/mf_topo_loader.hpp"
#include "winapi/media/mf/mf_topology.hpp"
#include "winapi/media/mfplat/mf_async.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfplat/mf_work_queues.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include <algorithm>
#include <atomic>
#include <functional>
#include <cstdarg>
#include <cstring>
#include <mutex>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstring>
#include <mutex>
#include <map>
#include <string>
#include <tuple>
#include <vector>

namespace vitreo::winapi::mfsessiontest {

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;


namespace ms = vitreo::winapi::mfsession;
using namespace vitreo::winapi::mfguid;
using Item = MfAttributeStore::Item;

enum : u32 { AttrSetUnknown = 27 };
enum : u32 { SrcGetCharacteristics = 7, SrcCreatePD = 8, SrcShutdown = 12 };
enum : u32 { PdCount = 33, PdByIndex = 34 };
enum : u32 { SdGetHandler = 34 };
enum : u32 { HMajor = 8 };
enum : u32 { NSetObject = 33, NConnect = 40 };
enum : u32 { TAddNode = 34, TGetNodeCount = 36, TGetNode = 37 };
// IMFMediaSession (mfidl.h).
enum : u32 { SGetEvent = 3, SSetTopology = 7, SClear = 8, SStart = 9, SPause = 10, SStop = 11, SClose = 12,
             SShutdown = 13, SGetClock = 14, SCaps = 15, SFullTopology = 16 };

inline std::string fmt(const char* f, ...) {
    char b[600];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

inline const char* session_event_name(u32 t) {
    static const std::map<u32, const char*> n = {
        {ms::kMEError, "MEError"}, {ms::kMEExtendedType, "MEExtendedType"},
        {ms::kMESessionTopologySet, "MESessionTopologySet"}, {ms::kMESessionTopologiesCleared, "MESessionTopologiesCleared"},
        {ms::kMESessionStarted, "MESessionStarted"}, {ms::kMESessionPaused, "MESessionPaused"},
        {ms::kMESessionStopped, "MESessionStopped"}, {ms::kMESessionClosed, "MESessionClosed"},
        {ms::kMESessionEnded, "MESessionEnded"}, {ms::kMESessionRateChanged, "MESessionRateChanged"},
        {ms::kMESessionScrubSampleComplete, "MESessionScrubSampleComplete"},
        {ms::kMESessionCapabilitiesChanged, "MESessionCapabilitiesChanged"},
        {ms::kMESessionTopologyStatus, "MESessionTopologyStatus"},
        {ms::kMESessionNotifyPresentationTime, "MESessionNotifyPresentationTime"},
        {ms::kMENewPresentation, "MENewPresentation"}, {ms::kMEEndOfPresentation, "MEEndOfPresentation"},
        {ms::kMEEndOfPresentationSegment, "MEEndOfPresentationSegment"},
        {ms::kMESequencerSourceTopologyUpdated, "MESequencerSourceTopologyUpdated"},
        {ms::kMESessionStreamSinkFormatChanged, "MESessionStreamSinkFormatChanged"},
        {ms::kMEStreamSinkFormatInvalidated, "MEStreamSinkFormatInvalidated"}};
    auto it = n.find(t);
    return it == n.end() ? "MEUnknown" : it->second;
}

inline std::string caps_text(u32 c, bool long_names) {
    static const std::pair<u32, const char*> k[] = {{0x1, "START"}, {0x2, "SEEK"}, {0x4, "PAUSE"},
                                                    {0x10, "RATE_FORWARD"}, {0x20, "RATE_REVERSE"},
                                                    {0x40, "DOES_NOT_USE_NETWORK"}};
    std::string s;
    for (const auto& [bit, name] : k)
        if (c & bit) s += (s.empty() ? "" : "|") + std::string(long_names ? "MFSESSIONCAP_" : "") + name;
    return s.empty() ? "0" : s;
}

inline const char* topo_status_name(u32 s) {
    switch (s) {
        case 0: return "MF_TOPOSTATUS_INVALID";
        case 100: return "MF_TOPOSTATUS_READY";
        case 200: return "MF_TOPOSTATUS_STARTED_SOURCE";
        case 210: return "MF_TOPOSTATUS_DYNAMIC_CHANGED";
        case 300: return "MF_TOPOSTATUS_SINK_SWITCHED";
        case 400: return "MF_TOPOSTATUS_ENDED";
        default: return "?";
    }
}

/// Folds consecutive repeats ("a,b,b,c" -> "a,b,c").
inline std::string fold(const std::vector<std::string>& v) {
    std::string out;
    std::string last;
    for (const auto& s : v) {
        if (s == last) continue;
        out += (out.empty() ? "" : ",") + s;
        last = s;
    }
    return out.empty() ? "none" : out;
}

class MfSessionTest : public MfSessionFixtureT<MfReaderFixture> {
protected:
    void SetUp() override {
        MfSessionFixtureT<MfReaderFixture>::SetUp();
        m0 = Recording::load("mf_session_probe", is64 ? 64 : 32);
        m6 = Recording::load("mf_m6_session_probe", is64 ? 64 : 32);
        mgr.services().now_100ns = [this] { return now.load(); };
        nv12 = ptype(MFMediaType_Video, mft::MFVideoFormat_NV12);
        flt = ptype(MFMediaType_Audio, mft::MFAudioFormat_Float);
    }

    Recording m0, m6;
    std::atomic<u64> now{10'000'000'000ull};
    GuestAddr nv12{0}, flt{0};

    // ---- small helpers --------------------------------------------------------
    u32 call_slot(GuestAddr self, u32 slot, std::vector<u64> rest) {
        rest.insert(rest.begin(), self);
        return mgr.runtime().call(marshaler, self, slot, rest.data(), rest.size());
    }
    GuestAddr out_call(GuestAddr self, u32 slot, std::vector<u64> rest, u32* hr_out = nullptr) {
        const GuestAddr o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        rest.push_back(o);
        const u32 h = call_slot(self, slot, std::move(rest));
        if (hr_out) *hr_out = h;
        return h == 0 ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
    }
    void rel(GuestAddr p) {
        if (p) (void)mgr.runtime().release(marshaler, p);
    }
    GuestAddr ptype(const MfGuid& major, const MfGuid& sub) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::MediaType, out), S_OK_HR);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
        auto obj = mgr.table().find_as<MfMediaTypeObject>(t);
        obj->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, major);
        obj->attrs.set_guid(marshaler, MF_MT_SUBTYPE, sub);
        return t;
    }

    // ---- partial topologies over grabber activates -------------------------------
    struct Branch {
        bool video{false};
        GuestAddr act{0};
        std::shared_ptr<FakeGrabberCallback> g;
    };
    struct Case {
        GuestAddr src{0}, pd{0}, topo{0};
        std::vector<Branch> b;
        u64 id{0};
    };
    /// ss_partial / M0's partial: every selected stream into a grabber
    /// activate (video typed @p vt, audio @p at).
    /// @p audio_act: an activate (or media sink) used for the audio branch
    /// instead of a grabber (AddRef'd here, released by free_case).
    Case open_case(const std::string& file, GuestAddr vt, GuestAddr at, GuestAddr audio_act = 0) {
        Case c;
        Opened o = open(file);
        EXPECT_EQ(o.hr, 0u) << file;
        c.src = o.cell;
        c.pd = out_call(c.src, SrcCreatePD, {});
        build_case(c, vt, at, audio_act);
        return c;
    }
    /// The partial topology of @p c.src over @p c.pd (both already set).
    void build_case(Case& c, GuestAddr vt, GuestAddr at, GuestAddr audio_act = 0) {
        const GuestAddr to = out_ptr();
        EXPECT_EQ(mf_create_topology(mgr, marshaler, to), S_OK_HR);
        c.topo = static_cast<GuestAddr>(rd_ptr(to));
        c.id = mgr.table().find_as<MfTopologyObject>(c.topo)->id();
        const GuestAddr cnt = alloc(4);
        (void)call_slot(c.pd, PdCount, {cnt});
        for (u32 i = 0; i < rd32(cnt); ++i) {
            const GuestAddr ps = out_ptr(), psd = out_ptr();
            (void)marshaler.write_u32(ps, 0);
            if (call_slot(c.pd, PdByIndex, {i, ps, psd}) != 0) continue;
            const GuestAddr sd = static_cast<GuestAddr>(rd_ptr(psd));
            if (!rd32(ps)) {
                rel(sd);
                continue;
            }
            const GuestAddr h = out_call(sd, SdGetHandler, {});
            const GuestAddr g = alloc(16);
            (void)call_slot(h, HMajor, {g});
            MfGuid major{};
            (void)MfAttributeStore::read_guid(marshaler, g, major);
            rel(h);
            Branch br;
            br.video = major == MFMediaType_Video;
            br.g = make_grabber_callback(false);
            if (!br.video && audio_act != 0) {
                mgr.runtime().add_ref(marshaler, audio_act);
                br.act = audio_act;
            } else {
                const GuestAddr ao = out_ptr();
                EXPECT_EQ(mf_create_sample_grabber_sink_activate(mgr, marshaler, br.video ? vt : at, br.g->cell, ao),
                          S_OK_HR);
                br.act = static_cast<GuestAddr>(rd_ptr(ao));
            }
            const GuestAddr no = out_ptr();
            EXPECT_EQ(mf_create_topology_node(mgr, marshaler, 1, no), S_OK_HR);
            const GuestAddr sn = static_cast<GuestAddr>(rd_ptr(no));
            EXPECT_EQ(call_slot(sn, AttrSetUnknown, {put_guid(ms::MF_TOPONODE_SOURCE), c.src}), 0u);
            EXPECT_EQ(call_slot(sn, AttrSetUnknown, {put_guid(ms::MF_TOPONODE_PRESENTATION_DESCRIPTOR), c.pd}), 0u);
            EXPECT_EQ(call_slot(sn, AttrSetUnknown, {put_guid(ms::MF_TOPONODE_STREAM_DESCRIPTOR), sd}), 0u);
            EXPECT_EQ(mf_create_topology_node(mgr, marshaler, 0, no), S_OK_HR);
            const GuestAddr on = static_cast<GuestAddr>(rd_ptr(no));
            EXPECT_EQ(call_slot(on, NSetObject, {br.act}), 0u);
            EXPECT_EQ(call_slot(c.topo, TAddNode, {sn}), 0u);
            EXPECT_EQ(call_slot(c.topo, TAddNode, {on}), 0u);
            EXPECT_EQ(call_slot(sn, NConnect, {0, on, 0}), 0u);
            rel(sn);
            rel(on);
            rel(sd);
            c.b.push_back(br);
        }
    }
    void free_case(Case& c) {
        for (auto& br : c.b) rel(br.act);
        rel(c.topo);
        rel(c.pd);
        if (c.src) {
            (void)call_slot(c.src, SrcShutdown, {});
            rel(c.src);
        }
        c = Case{};
    }

    // ---- the session -----------------------------------------------------------
    struct Sess {
        GuestAddr cell{0};
        std::shared_ptr<MfMediaSessionObject> obj;
        std::vector<u64> ids;  ///< topologies the case names t1, t2, ...
        std::vector<u32> types;
        std::vector<std::string> rows;  ///< ordered event rows
        u32 format_changed{0};
    };
    Sess make_session() {
        Sess s;
        const GuestAddr o = out_ptr();
        EXPECT_EQ(mf_create_media_session(mgr, marshaler, 0, o), S_OK_HR);
        s.cell = static_cast<GuestAddr>(rd_ptr(o));
        s.obj = mgr.table().find_as<MfMediaSessionObject>(s.cell);
        return s;
    }
    std::string topo_tag(Sess& s, const Item& v) {
        if (v.vt != kVtUnknown || !v.punk) return v.vt == 0 ? "VT_EMPTY" : fmt("vt%u", v.vt);
        auto t = mgr.table().find_as<MfTopologyObject>(v.punk);
        if (!t) return "other";
        for (usize i = 0; i < s.ids.size(); ++i)
            if (s.ids[i] == t->id()) return fmt("t%zu", i + 1);
        return "unnamed";
    }
    /// Takes every waiting event (GetEvent NO_WAIT) in the probe's format;
    /// @p m6 adds the M6 probe's extras (topology tags, values, times).
    void drain(Sess& s, bool m6fmt) {
        for (;;) {
            u32 h = 0;
            const GuestAddr ev = out_call(s.cell, SGetEvent, {1}, &h);
            if (h != 0 || !ev) break;
            auto e = mgr.table().find_as<MfMediaEventObject>(ev);
            ASSERT_TRUE(e);
            const u32 t = e->type();
            s.types.push_back(t);
            if (t == ms::kMESessionStreamSinkFormatChanged) {
                ++s.format_changed;
                rel(ev);
                continue;
            }
            std::string extra;
            const Item& v = e->value();
            if (t == ms::kMESessionTopologyStatus) {
                extra = std::string(" ") + topo_status_name(e->attrs.get_u32(ms::MF_EVENT_TOPOLOGY_STATUS).value_or(0));
                if (m6fmt) extra += " " + topo_tag(s, v);
            } else if (t == ms::kMESessionTopologySet && m6fmt) {
                extra = " " + topo_tag(s, v);
            } else if (t == ms::kMESessionCapabilitiesChanged) {
                const auto c = e->attrs.get_u32(ms::MF_EVENT_SESSIONCAPS);
                const auto d = e->attrs.get_u32(ms::MF_EVENT_SESSIONCAPS_DELTA);
                extra = " caps=" + (c ? caps_text(*c, false) : std::string("absent")) +
                        " delta=" + (d ? caps_text(*d, false) : std::string("absent"));
            } else if (t == ms::kMESessionNotifyPresentationTime && m6fmt) {
                auto u = [&](const MfGuid& k) {
                    const auto x = e->attrs.get_u64(k);
                    return x ? std::to_string(static_cast<long long>(*x)) : std::string("absent");
                };
                extra = " start=" + u(ms::MF_EVENT_START_PRESENTATION_TIME) + " offset=" + u(ms::MF_EVENT_PRESENTATION_TIME_OFFSET) +
                        " at_output=" + u(ms::MF_EVENT_START_PRESENTATION_TIME_AT_OUTPUT);
            } else if (t == ms::kMESessionRateChanged && m6fmt) {
                float f = 0;
                std::memcpy(&f, v.raw.data(), 4);
                extra = v.vt == 4 ? fmt(" value=VT_R4 %.3f", static_cast<double>(f)) : fmt(" value=vt%u", v.vt);
            } else if (t == ms::kMENewPresentation && m6fmt) {
                // mf_m6_session_sections.c ss_hook: the value's type, then the
                // section's answer to it (the sequencer queues the topology).
                extra = v.vt == 13 ? " value=VT_UNKNOWN" : v.vt == 0 ? " value=VT_EMPTY" : fmt(" value=vt%u", v.vt);
                if (v.vt == 13 && v.punk && on_new_presentation) extra += on_new_presentation(s, v.punk);
            } else if (t == ms::kMEExtendedType && m6fmt) {
                extra = " extended=00000000 " + guid_text(e->ext_type()) +
                        (v.vt == 0 ? " value=VT_EMPTY" : v.vt == kVtLpwstr ? " value=VT_LPWSTR" : fmt(" value=vt%u", v.vt)) +
                        fmt(" attributes=%zu", e->attrs.count());
            } else if (m6fmt && (t == ms::kMESessionStarted || t == ms::kMESessionStopped || t == ms::kMESessionPaused ||
                                 t == ms::kMESessionClosed || t == ms::kMESessionEnded || t == ms::kMEError ||
                                 t == ms::kMESessionTopologiesCleared)) {
                extra = v.vt == 0 ? " value=VT_EMPTY" : fmt(" value=vt%u", v.vt);
            }
            s.rows.push_back(fmt("event %s -> %08x%s", session_event_name(t), e->status(), extra.c_str()));
            rel(ev);
        }
    }
    /// The answer to MENewPresentation (mf_m6_seq_sections.c
    /// seq_on_new_presentation), its text appended to the event's row.
    std::function<std::string(Sess&, GuestAddr pd)> on_new_presentation;
    /// mf_probe_common.h guid_name for a GUID it has no name for.
    static std::string guid_text(const MfGuid& g) {
        u8 b[16];
        std::memcpy(b, &g, 16);
        u32 d1;
        u16 d2, d3;
        std::memcpy(&d1, b, 4);
        std::memcpy(&d2, b + 4, 2);
        std::memcpy(&d3, b + 6, 2);
        return fmt("{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", d1, d2, d3, b[8], b[9], b[10], b[11], b[12], b[13],
                   b[14], b[15]);
    }
    bool seen(const Sess& s, u32 type, usize from) const {
        for (usize i = from; i < s.types.size(); ++i)
            if (s.types[i] == type) return true;
        return false;
    }
    /// Steps virtual time (20 ms a step) until @p type arrives after event
    /// index @p from; false after 4000 steps.
    bool run_until(Sess& s, u32 type, usize from, bool m6fmt) {
        for (int i = 0; i < 4000; ++i) {
            drain(s, m6fmt);
            if (seen(s, type, from)) return true;
            step();
        }
        ADD_FAILURE() << "no " << session_event_name(type) << "; engine:\n" << s.obj->debug_state();
        return false;
    }
    /// Steps virtual time until the session is idle and quiet.
    void settle(Sess& s, bool m6fmt, int steps = 30) {
        for (int i = 0; i < 400; ++i) {
            drain(s, m6fmt);
            if (s.obj->idle() && --steps <= 0) break;
            step();
        }
        drain(s, m6fmt);
    }
    /// Waits for @p type without moving virtual time (controls that must
    /// land while the clip plays).
    bool wait_still(Sess& s, u32 type, usize from) {
        for (int i = 0; i < 2000; ++i) {
            drain(s, true);
            if (seen(s, type, from)) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }
    void quiet(Sess& s) {
        for (int i = 0; i < 2000 && !s.obj->idle(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        drain(s, true);
    }
    void step() {
        now += 200'000;
        if (auto c = clock_of_current()) c->host_retime(marshaler);
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    std::shared_ptr<MfPresentationClockObject> clock_of_current() {
        return current ? mgr.table().find_as<MfPresentationClockObject>(current->obj->clock_cell()) : nullptr;
    }
    Sess* current{nullptr};

    u32 caps(Sess& s) {
        const GuestAddr p = alloc(4);
        (void)marshaler.write_u32(p, 0);
        const u32 h = call_slot(s.cell, SCaps, {p});
        EXPECT_EQ(h, 0u);
        return rd32(p);
    }
    u32 start_empty(Sess& s) {
        const GuestAddr pv = alloc(24);
        fill(pv, 24, 0);
        return call_slot(s.cell, SStart, {put_guid(MfGuid{}), pv});
    }
    u32 start_i8(Sess& s, i64 t) {
        const GuestAddr pv = alloc(24);
        fill(pv, 24, 0);
        (void)marshaler.write_u16(pv, kVtI8);
        (void)marshaler.write_u64(pv + 8, static_cast<u64>(t));
        return call_slot(s.cell, SStart, {put_guid(MfGuid{}), pv});
    }
    std::vector<std::string> full_nodes(GuestAddr t, const std::string& prefix) {
        std::vector<std::string> out;
        auto top = mgr.table().find_as<MfTopologyObject>(t);
        if (!top) return out;
        static const char* kinds[] = {"MF_TOPOLOGY_OUTPUT_NODE", "MF_TOPOLOGY_SOURCESTREAM_NODE",
                                      "MF_TOPOLOGY_TRANSFORM_NODE", "MF_TOPOLOGY_TEE_NODE"};
        const auto nodes = top->nodes();
        out.push_back(fmt("%s: nodes=%zu", prefix.c_str(), nodes.size()));
        for (const auto& n : nodes) {
            std::string s = kinds[n->type()];
            if (n->type() == 2) {
                const auto id = n->attrs.get_guid(ms::MF_TOPONODE_TRANSFORM_OBJECTID).value_or(MfGuid{});
                s += id == mft::CLSID_CMSH264DecoderMFT ? " CLSID_CMSH264DecoderMFT"
                     : id == mft::CLSID_MSAACDecMFT     ? " CLSID_MSAACDecMFT"
                     : id == mft::CLSID_CColorConvertDMO ? " CLSID_CColorConvertDMO"
                                                         : " ?";
            }
            out.push_back(prefix + " node: " + s);
        }
        return out;
    }
    /// M0's grabber row: "<p>: samples>0=1 samples=24 starts=1 ...".
    std::string m0_summary(FakeGrabberCallback& g, const std::string& prefix, bool counts) {
        settle_calls(g);
        std::lock_guard<std::mutex> lock(g.mu);
        auto count = [&](const char* name) {
            int n = 0;
            for (const auto& s : g.order)
                if (s.rfind(std::string("g.") + name + "(", 0) == 0) ++n;
            return n;
        };
        const int samples = count("OnProcessSample");
        const std::string sc = counts ? fmt("samples>0=%d samples=%d", samples > 0, samples) : "samples>0=- samples=-";
        return fmt("%s: %s starts=%d stops=%d pauses=%d restarts=%d rates=%d clocks=%d shutdowns=%d", prefix.c_str(),
                   sc.c_str(), count("OnClockStart"), count("OnClockStop"), count("OnClockPause"), count("OnClockRestart"),
                   count("OnClockSetRate"), count("OnSetPresentationClock"), count("OnShutdown"));
    }
    /// M0's order rows: "order" folds repeats (g_note), "clock order" lists
    /// every clock call (the probe's clock_order has no fold).
    std::string m0_order(FakeGrabberCallback& g, bool with_samples) {
        std::lock_guard<std::mutex> lock(g.mu);
        std::vector<std::string> names;
        for (const auto& s : g.order) {
            const std::string n = s.substr(2, s.find('(') - 2);
            if (!with_samples && n == "OnProcessSample") continue;
            names.push_back(n);
        }
        if (with_samples) return fold(names);
        std::string out;
        for (const auto& n : names) out += (out.empty() ? "" : ",") + n;
        return out.empty() ? "none" : out;
    }
    std::string sample_times(FakeGrabberCallback& g) {
        std::lock_guard<std::mutex> lock(g.mu);
        long long first = 0, last = 0, prev = -1;
        bool asc = true, any = false;
        const bool x64 = is64;
        for (const auto& a : g.sample_args) {
            const long long t = x64 ? static_cast<long long>(a[3]) : static_cast<long long>((a[3] & 0xFFFFFFFFull) | (a[4] << 32));
            if (!any) first = t;
            any = true;
            last = t;
            if (t < prev) asc = false;
            prev = t;
        }
        return fmt("00000000 first=%lld last=%lld ascending=%d", first, last, asc ? 1 : 0);
    }


    // ---- mf_m6_session_sections.c formats ----------------------------------------
    /// sg_rows: "<tag> video grabber: samples=N first=F last=L" and the
    /// folded order with the M6 argument forms.
    std::vector<std::string> sg_rows(const std::string& tag, Case& c) {
        std::vector<std::string> out;
        for (auto& br : c.b) {
            settle_calls(*br.g);
            std::lock_guard<std::mutex> lock(br.g->mu);
            std::vector<std::string> names;
            long long first = 0, last = 0;
            int n = 0;
            const bool x64 = is64;
            usize si = 0;
            for (const auto& e : br.g->order) {
                const std::string name = e.substr(2, e.find('(') - 2);
                const std::string args = e.substr(e.find('(') + 1, e.size() - e.find('(') - 2);
                if (name == "OnClockStart") names.push_back("OnClockStart(" + args.substr(args.find(',') + 1) + ")");
                else if (name == "OnClockSetRate" || name == "OnSetPresentationClock") names.push_back(name + "(" + args + ")");
                else if (name == "OnProcessSample") {
                    const auto& a = br.g->sample_args[si++];
                    const long long t = x64 ? static_cast<long long>(a[3]) : static_cast<long long>((a[3] & 0xFFFFFFFFull) | (a[4] << 32));
                    if (n == 0) first = t;
                    last = t;
                    ++n;
                    names.push_back(name);
                } else names.push_back(name);
            }
            const std::string w = br.video ? "video" : "audio";
            out.push_back(fmt("%s %s grabber: samples=%d first=%lld last=%lld", tag.c_str(), w.c_str(), n, first, last));
            out.push_back(fmt("%s %s grabber order: %s", tag.c_str(), w.c_str(), fold(names).c_str()));
            br.g->order.clear();
            br.g->sample_args.clear();
        }
        return out;
    }
    void ss_flush(Sess& s, const std::string& tag, std::vector<std::string>& got) {
        drain(s, true);
        for (const auto& r : s.rows) got.push_back(tag + " " + r);
        if (s.format_changed) got.push_back(fmt("%s event MESessionStreamSinkFormatChanged (unordered) -> 00000000 count=%u", tag.c_str(), s.format_changed));
        s.rows.clear();
        s.format_changed = 0;
    }
    void ss_close(Sess& s, const std::string& tag, std::vector<std::string>& got) {
        const usize mk = s.types.size();
        const u32 h = call_slot(s.cell, SClose, {});
        got.push_back(fmt("%s Close -> %08x", tag.c_str(), h));
        if (h == 0) EXPECT_TRUE(run_until(s, ms::kMESessionClosed, mk, true)) << tag;
        ss_flush(s, tag, got);
        got.push_back(fmt("%s Shutdown -> %08x", tag.c_str(), call_slot(s.cell, SShutdown, {})));
    }
    void ss_caps(Sess& s, const std::string& what, std::vector<std::string>& got) {
        got.push_back(what + " -> 00000000 " + caps_text(caps(s), false));
    }
    void full_rows(Sess& s, const std::string& tag, u32 flags, u64 id, std::vector<std::string>& got) {
        const GuestAddr o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        const u32 h = is64 ? call_slot(s.cell, SFullTopology, {flags, id, o})
                           : call_slot(s.cell, SFullTopology, {flags, id & 0xFFFFFFFFull, id >> 32, o});
        const GuestAddr t = h == 0 ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
        std::string name = "NULL";
        u32 n = 0;
        if (t) {
            Item v;
            v.vt = kVtUnknown;
            v.punk = t;
            name = topo_tag(s, v);
            n = static_cast<u32>(mgr.table().find_as<MfTopologyObject>(t)->nodes().size());
        }
        got.push_back(fmt("%s -> %08x %s nodes=%u", tag.c_str(), h, name.c_str(), n));
        rel(t);
    }
    /// A Start (VT_EMPTY) and the events up to @p until (bounded).
    void start_wait(Sess& s, const std::string& row, u32 until, std::vector<std::string>& got) {
        const usize mk = s.types.size();
        got.push_back(fmt("%s -> %08x", row.c_str(), start_empty(s)));
        if (until) EXPECT_TRUE(run_until(s, until, mk, true)) << row;
    }
    /// "OnSetPresentationClock(clock),OnClockStart(<clock time>)": a sink
    /// added to a running clock is told its current time, which is no
    /// contract (recorded 8345904 / 8354419 for the same row).
    static std::string norm_join(std::string l) {
        const std::string k = "OnSetPresentationClock(clock),OnClockStart(";
        const usize p = l.find(k);
        if (p == std::string::npos) return l;
        const usize a = p + k.size(), b = l.find(')', a);
        const std::string v = l.substr(a, b - a);
        if (l.find("OnClockStart(", b) != std::string::npos) l.replace(a, b - a, "now");
        return l;
    }
    static std::vector<std::string> norm(std::vector<std::string> v) {
        for (auto& l : v) l = norm_join(l);
        return v;
    }

    /// Rows of @p sec from the first one starting with @p from up to (not
    /// including) the first one after it starting with @p until.
    static std::vector<std::string> slice(const Recording& r, const std::string& sec, const std::string& from,
                                          const std::string& until) {
        std::vector<std::string> out;
        bool on = false;
        for (const auto& l : r.section(sec)) {
            if (!on && l.rfind(from, 0) == 0) on = true;
            else if (on && !until.empty() && l.rfind(until, 0) == 0) break;
            if (on) out.push_back(l);
        }
        return out;
    }
    static std::vector<std::string> with_prefix(const std::vector<std::string>& v, const std::string& p) {
        std::vector<std::string> out;
        for (const auto& l : v)
            if (l.rfind(p, 0) == 0) out.push_back(l);
        return out;
    }
};

inline void expect_rows(const std::vector<std::string>& want, const std::vector<std::string>& got) {
    const usize n = std::min(want.size(), got.size());
    for (usize i = 0; i < n; ++i) {
        if (want[i] != got[i]) {
            std::string ctx;
            for (usize k = 0; k < got.size(); ++k) ctx += "\n    " + got[k];
            ADD_FAILURE() << "row " << i << "\n  want: " << want[i] << "\n  got:  " << got[i] << "\n  all got:" << ctx;
            return;
        }
    }
    EXPECT_EQ(want.size(), got.size()) << (want.size() > n ? "missing: " + want[n] : "extra: " + got[n]);
}

}  // namespace vitreo::winapi::mfsessiontest
