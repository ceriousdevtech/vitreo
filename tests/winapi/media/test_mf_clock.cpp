// The presentation clock, the system time source, IMFTimer and
// MFShutdownObject, replaying mf_m6_session_probe{64,32}.expected sections ==
// Clock, == Clock timers, == System time source and the MFShutdownObject rows
// of == Small exports (tools/oracle_probe/mf_m6_session_probe.c). Each test
// repeats the probe's calls in the probe's order; state sinks are guest
// objects that log the calls as the probe's sinks do.
#include "mf_platform_fixture.hpp"
#include "mf_oracle_replay.hpp"

#include "winapi/com/ole32/com_core.hpp"
#include "winapi/media/mf/mf_clock.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mf/mf_topology.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "vitreo/com_iids.hpp"

#include <cstring>
#include <string>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

namespace ms = vitreo::winapi::mfsession;

constexpr i64 kCurrent = 0x7fffffffffffffffll;
constexpr u32 E_FAIL_HR = 0x80004005u;
// IMFClock / IMFPresentationClock slots.
enum : u32 { GetClockCharacteristics = 3, GetCorrelatedTime, GetContinuityKey, GetState, GetProperties,
             SetTimeSource, GetTimeSource, GetTime, AddClockStateSink, RemoveClockStateSink, Start, Stop, Pause };

u32 bits_of(float f) {
    u32 b = 0;
    std::memcpy(&b, &f, 4);
    return b;
}
float float_of(u32 b) {
    float f = 0;
    std::memcpy(&f, &b, 4);
    return f;
}
std::string state_name(u32 s) {
    static const char* n[] = {"MFCLOCK_STATE_INVALID", "MFCLOCK_STATE_RUNNING", "MFCLOCK_STATE_STOPPED",
                              "MFCLOCK_STATE_PAUSED"};
    return s < 4 ? n[s] : "?";
}
std::string g_fmt(float f) {
    char b[32];
    std::snprintf(b, sizeof b, "%g", static_cast<double>(f));
    return b;
}

class MfClockTest : public MfPlatformFixture {
protected:
    void SetUp() override {
        MfPlatformFixture::SetUp();
        rec = Recording::load("mf_m6_session_probe", is64 ? 64 : 32);
    }

    // ---- rows ---------------------------------------------------------------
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
                EXPECT_EQ(l.substr(name.size() + 2), value) << l;
                return;
            }
        }
        ADD_FAILURE() << "no recorded fact '" << name << "' in " << sec;
    }
    bool has_line(const std::string& line) {
        const auto l = rec.section(sec);
        return std::find(l.begin(), l.end(), line) != l.end();
    }

    // ---- guest state sinks (the probe's ProbeSink) ---------------------------
    struct Sink {
        std::string name;
        std::string log;
        u32 fail{0};
        GuestAddr cell{0};
    };
    std::mutex order_mutex;
    std::string order;
    std::vector<std::unique_ptr<Sink>> sinks;
    void add_call(Sink& s, const std::string& call) {
        std::lock_guard<std::mutex> lock(order_mutex);
        if (!s.log.empty()) s.log += ",";
        s.log += call;
        if (!order.empty()) order += ",";
        order += s.name + "." + call;
    }
    std::string sys_text(i64 v) { return v > 0 ? ">0" : v == 0 ? "0" : "<0"; }
    std::string off_text(i64 v) { return v == kCurrent ? "CURRENT" : std::to_string(v); }
    i64 arg64(const u64* a, usize i) {
        // i: the 64-bit parameter's position after `this` (1-based).
        if (is64) return static_cast<i64>(a[i]);
        return static_cast<i64>((a[2 * i - 1] & 0xFFFFFFFFull) | (a[2 * i] << 32));
    }
    Sink& sink(const std::string& name, GuestAddr cell_iid_holder = 0) {
        (void)cell_iid_holder;
        sinks.push_back(std::make_unique<Sink>());
        Sink& s = *sinks.back();
        s.name = name;
        s.cell = make_fake({ms::IID_IMFClockStateSink});
        Sink* p = &s;
        auto& f = fake(s.cell);
        f.slots[3] = [this, p](Marshaler&, const u64* a, usize) -> u32 {
            add_call(*p, "OnClockStart(" + sys_text(arg64(a, 1)) + "," + off_text(arg64(a, 2)) + ")");
            return p->fail;
        };
        for (u32 slot : {4u, 5u, 6u}) {
            static const char* n[] = {"OnClockStop", "OnClockPause", "OnClockRestart"};
            f.slots[slot] = [this, p, slot](Marshaler&, const u64* a, usize) -> u32 {
                add_call(*p, std::string(n[slot - 4]) + "(" + sys_text(arg64(a, 1)) + ")");
                return p->fail;
            };
        }
        f.slots[7] = [this, p](Marshaler&, const u64* a, usize) -> u32 {
            const u32 bits = static_cast<u32>(is64 ? a[2] : a[3]);
            add_call(*p, "OnClockSetRate(" + sys_text(arg64(a, 1)) + "," + g_fmt(float_of(bits)) + ")");
            return p->fail;
        };
        return s;
    }
    void settle() {
        if (!clock_obj) return;
        EXPECT_TRUE(eventually([this] { return clock_obj->host_notifications_idle(); }, 3000));
    }
    void flush_sink(const std::string& prefix, Sink& s) {
        settle();
        std::lock_guard<std::mutex> lock(order_mutex);
        F(prefix + " " + s.name + " calls", s.log.empty() ? "none" : s.log);
        s.log.clear();
    }
    void flush_order(const std::string& prefix) {
        settle();
        std::lock_guard<std::mutex> lock(order_mutex);
        F(prefix + " order", order.empty() ? "none" : order);
        order.clear();
    }

    // ---- the clock ----------------------------------------------------------
    GuestAddr new_clock() {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mf_create_presentation_clock(mgr, marshaler, out), S_OK_HR);
        const GuestAddr c = static_cast<GuestAddr>(rd_ptr(out));
        clock_obj = mgr.table().find_as<MfPresentationClockObject>(c);
        return c;
    }
    GuestAddr new_ts() {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mf_create_system_time_source(mgr, marshaler, out), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    GuestAddr cell(GuestAddr c, const MfGuid& iid) {
        const auto [h, p] = qi(MfIface::PresentationClock, c, iid);
        EXPECT_EQ(h, S_OK_HR);
        return p;
    }
    u32 C(GuestAddr c, u32 slot, std::vector<u64> args = {}) { return hr(MfIface::PresentationClock, c, slot, std::move(args)); }
    u32 start(GuestAddr c, i64 off) {
        std::vector<u64> a;
        push64(a, static_cast<u64>(off));
        return C(c, Start, a);
    }
    u32 set_rate(GuestAddr rc, bool thin, float rate) {
        cpu.sse.xmm[2].u32_[0] = bits_of(rate);
        return hr(MfIface::RateControl, rc, 3, {thin ? 1u : 0u, bits_of(rate)});
    }
    i64 get_time(GuestAddr c, u32* h = nullptr) {
        const GuestAddr out = alloc(8);
        fill(out, 8, 0xCC);
        const u32 r = C(c, GetTime, {out});
        if (h) *h = r;
        return static_cast<i64>(rd64(out));
    }
    std::string state_row(GuestAddr c, const std::string& prefix) {
        const GuestAddr out = out_ptr();
        const u32 h = C(c, GetState, {0, out});
        T(prefix + " GetState", h, state_name(rd32(out)));
        u32 th = 0;
        const i64 t = get_time(c, &th);
        if (th == 0) T(prefix + " GetTime", th, t == 0 ? "0" : t > 0 ? ">0" : "<0");
        else T(prefix + " GetTime", th);
        return {};
    }
    u32 refs_of(GuestAddr p) {
        if (mgr.table().find(p)) {
            (void)mgr.table().add_ref(p);
            return mgr.runtime().release(marshaler, p);
        }
        return fake(p).refs;
    }
    void rel(GuestAddr p) { if (p) (void)mgr.runtime().release(marshaler, p); }

    Recording rec;
    std::string sec;
    std::shared_ptr<MfPresentationClockObject> clock_obj;
};

/// IMarshal (decided): the clock aggregates one free-threaded marshaler
/// (Learn CoCreateFreeThreadedMarshaler, the clock as the outer unknown),
/// made at the first QI, released with the clock; IMarshal's IUnknown is the
/// clock's; no marshaler service: refused.
TEST_P(MfClockTest, MarshalAggregatesOneFreeThreadedMarshaler) {
    const MfGuid kIidMarshal = kIID_IMarshal;
    const GuestAddr c = new_clock();
    const auto [h1, m1] = qi(MfIface::PresentationClock, c, kIidMarshal);
    EXPECT_EQ(h1, S_OK_HR);
    ASSERT_NE(m1, 0u);
    const auto [h2, m2] = qi(MfIface::PresentationClock, c, kIidMarshal);
    EXPECT_EQ(h2, S_OK_HR);
    EXPECT_EQ(m2, m1);
    EXPECT_EQ(ftm_created.load(), 1u);
    // Identity: IMarshal's QueryInterface(IUnknown) is the clock's IUnknown.
    const auto [hu, unk] = qi(MfIface::PresentationClock, c, kIID_IUnknown);
    const GuestAddr o = out_ptr();
    EXPECT_EQ(mgr.runtime().query(marshaler, m1, put_guid(kIID_IUnknown), o), S_OK_HR);
    EXPECT_EQ(rd_ptr(o), unk);
    rel(static_cast<GuestAddr>(rd_ptr(o)));
    rel(unk);
    (void)hu;
    // The interface pointers hold the clock (their AddRef went to it).
    rel(m1);
    rel(m2);
    EXPECT_EQ(ftm_released.load(), 0u);
    rel(c);
    EXPECT_EQ(ftm_released.load(), 1u);
    // Without the service (production with the gate off): refused.
    mgr.services().create_free_threaded_marshaler = nullptr;
    const GuestAddr c2 = new_clock();
    EXPECT_EQ(qi(MfIface::PresentationClock, c2, kIidMarshal).first, E_NOINTERFACE_HR);
    rel(c2);
}

TEST_P(MfClockTest, ClockRowsReplay) {
    sec = "Clock";
    T("MFCreatePresentationClock(NULL)", mf_create_presentation_clock(mgr, marshaler, 0));
    const GuestAddr c = new_clock();
    T("MFCreatePresentationClock", S_OK_HR);
    for (const auto& [iid, name] : std::vector<std::pair<MfGuid, std::string>>{
             {ms::IID_IMFPresentationClock, "IID_IMFPresentationClock"}, {ms::IID_IMFClock, "IID_IMFClock"},
             {ms::IID_IMFRateControl, "IID_IMFRateControl"}, {ms::IID_IMFRateSupport, "IID_IMFRateSupport"},
             {ms::IID_IMFTimer, "IID_IMFTimer"}, {ms::IID_IMFShutdown, "IID_IMFShutdown"},
             {ms::IID_IMFClockStateSink, "IID_IMFClockStateSink"},
             {ms::IID_IMFPresentationTimeSource, "{7ff12cce-f76f-41c2-863b-1666c8e5e139}"},
             {ms::IID_IMFGetService, "IID_IMFGetService"}, {ms::IID_IMFAttributes, "IID_IMFAttributes"},
             // IMarshal: the free-threaded marshaler aggregated (MfMarshalHooks).
             {kIID_IMarshal, "{00000003-0000-0000-c000-000000000046}"}}) {
        const auto [h, p] = qi(MfIface::PresentationClock, c, iid);
        T("clock QI " + name, h);
        rel(p);
    }
    const GuestAddr out = out_ptr();
    T("no source GetState", C(c, GetState, {0, out}), state_name(rd32(out)));
    T("GetState(NULL)", C(c, GetState, {0, 0}));
    {
        u32 h = 0;
        const i64 t = get_time(c, &h);
        T("no source GetTime", h, static_cast<u64>(t) == 0xCCCCCCCCCCCCCCCCull ? "unchanged" : std::to_string(t));
        const GuestAddr o = alloc(8);
        (void)memory.write_u64(o, 0);
        T("no source GetTimeSource", C(c, GetTimeSource, {o}), rd_ptr(o) ? "set" : "null");
        const GuestAddr ct = alloc(16);
        T("no source GetCorrelatedTime", C(c, GetCorrelatedTime, {0, ct, ct + 8}));
        fill(out, 8, 0xCC);
        T("no source GetClockCharacteristics", C(c, GetClockCharacteristics, {out}), rd32(out) == 0xCCCCCCCCu ? "unchanged" : std::to_string(rd32(out)));
        T("no source GetProperties", C(c, GetProperties, {alloc(48)}));
        T("no source GetContinuityKey", C(c, GetContinuityKey, {out}), std::to_string(rd32(out)));
        T("no source Start(0)", start(c, 0));
        T("no source Stop", C(c, Stop));
        T("no source Pause", C(c, Pause));
    }
    Sink& s1 = sink("s1");
    Sink& s2 = sink("s2");
    T("AddClockStateSink(NULL)", C(c, AddClockStateSink, {0}));
    T("RemoveClockStateSink(absent)", C(c, RemoveClockStateSink, {s1.cell}));
    T("AddClockStateSink s1", C(c, AddClockStateSink, {s1.cell}));
    T("AddClockStateSink s1 again", C(c, AddClockStateSink, {s1.cell}));
    T("AddClockStateSink s2", C(c, AddClockStateSink, {s2.cell}));
    T("s1 refcount after two adds", S_OK_HR, std::to_string(refs_of(s1.cell)));
    T("SetTimeSource(NULL)", C(c, SetTimeSource, {0}));
    const GuestAddr ts = new_ts();
    T("MFCreateSystemTimeSource", S_OK_HR);
    T("SetTimeSource(system)", C(c, SetTimeSource, {ts}));
    {
        const GuestAddr o = out_ptr();
        const u32 h = C(c, GetTimeSource, {o});
        T("GetTimeSource", h, rd_ptr(o) == ts ? "same" : "other");
        rel(static_cast<GuestAddr>(rd_ptr(o)));
    }
    T("GetClockCharacteristics", C(c, GetClockCharacteristics, {out}), std::to_string(rd32(out)));
    {
        const GuestAddr p = alloc(48);
        const u32 h = C(c, GetProperties, {p});
        char b[160];
        std::snprintf(b, sizeof b, "corr %llu id %s flags %u freq %llu tol %u jitter %u",
                      static_cast<unsigned long long>(rd64(p)), read_bytes(p + 8, 16) == std::vector<u8>(16, 0) ? "GUID_NULL" : "?",
                      rd32(p + 24), static_cast<unsigned long long>(rd64(p + 32)), rd32(p + 40), rd32(p + 44));
        T("GetProperties", h, b);
    }
    T("GetContinuityKey", C(c, GetContinuityKey, {out}), std::to_string(rd32(out)));
    state_row(c, "stopped");
    flush_sink("SetTimeSource", s1);
    flush_sink("SetTimeSource", s2);
    flush_order("SetTimeSource");
    T("Stop from stopped", C(c, Stop));
    flush_sink("Stop from stopped", s1);
    flush_order("Stop from stopped");
    T("Pause from stopped", C(c, Pause));
    state_row(c, "after Pause from stopped");
    flush_sink("Pause from stopped", s1);
    flush_order("Pause from stopped");
    T("Start(CURRENT) from stopped", start(c, kCurrent));
    state_row(c, "after Start(CURRENT) from stopped");
    flush_sink("Start(CURRENT) from stopped", s1);
    flush_order("Start(CURRENT) from stopped");
    T("Stop", C(c, Stop));
    T("Start(10000000) from stopped", start(c, 10000000));
    flush_sink("Start(1s) from stopped", s1);
    flush_sink("Start(1s) from stopped", s2);
    flush_order("Start(1s) from stopped");
    i64 t = get_time(c);
    F("running GetTime >= start offset", t >= 10000000 ? "yes" : "no");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    i64 t2 = get_time(c);
    F("running GetTime monotonic", t2 > t ? "yes" : "no");
    {
        const GuestAddr ct = alloc(16);
        const u32 h = C(c, GetCorrelatedTime, {0, ct, ct + 8});
        T("running GetCorrelatedTime", h, static_cast<i64>(rd64(ct)) >= t2 ? "clock>=last" : "clock<last");
        const i64 d = static_cast<i64>(mgr.services().now_100ns()) - static_cast<i64>(rd64(ct + 8));
        F("correlated system time vs MFGetSystemTime", d >= 0 && d < 10000000 ? "within 1s" : "other");
    }
    T("Start(CURRENT) while running", start(c, kCurrent));
    flush_sink("Start(CURRENT) while running", s1);
    flush_order("Start(CURRENT) while running");
    T("Start(50000000) while running", start(c, 50000000));
    t = get_time(c);
    F("GetTime after Start(5s) while running", t >= 50000000 && t < 60000000 ? "5s+" : "other");
    flush_sink("Start(5s) while running", s1);
    flush_order("Start(5s) while running");
    T("Pause while running", C(c, Pause));
    t = get_time(c);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    t2 = get_time(c);
    F("paused GetTime frozen", t == t2 ? "yes" : "no");
    state_row(c, "paused");
    flush_sink("Pause while running", s1);
    flush_order("Pause while running");
    T("Pause while paused", C(c, Pause));
    flush_sink("Pause while paused", s1);
    flush_order("Pause while paused");
    T("Start(CURRENT) from paused", start(c, kCurrent));
    t2 = get_time(c);
    F("resume continues from pause point", t2 >= t && t2 < t + 5000000 ? "yes" : "no");
    flush_sink("Start(CURRENT) from paused", s1);
    flush_order("Start(CURRENT) from paused");
    (void)C(c, Pause);
    flush_sink("pause again", s1);
    flush_order("pause again");
    T("Start(20000000) from paused", start(c, 20000000));
    t2 = get_time(c);
    F("GetTime after Start(2s) from paused", t2 >= 20000000 && t2 < 30000000 ? "2s+" : "other");
    flush_sink("Start(2s) from paused", s1);
    flush_order("Start(2s) from paused");
    (void)C(c, Pause);
    T("Stop from paused", C(c, Stop));
    state_row(c, "after Stop");
    flush_sink("pause then Stop from paused", s1);
    flush_order("pause then Stop from paused");
    T("Stop twice", C(c, Stop));
    flush_sink("Stop twice", s1);
    flush_order("Stop twice");
    T("GetContinuityKey after transitions", C(c, GetContinuityKey, {out}), std::to_string(rd32(out)));
    const GuestAddr rc = cell(c, ms::IID_IMFRateControl);
    const auto get_rate = [&](GuestAddr pthin, std::string& text) {
        const GuestAddr pr = alloc(4);
        if (pthin) (void)memory.write_u32(pthin, 7);
        (void)memory.write_u32(pr, bits_of(-99.0f));
        const u32 h = hr(MfIface::RateControl, rc, 4, {pthin, pr});
        text = (pthin ? "thin " + std::to_string(rd32(pthin)) + " " : std::string()) + "rate " + g_fmt(float_of(rd32(pr)));
        return h;
    };
    std::string text;
    u32 h = get_rate(alloc(4), text);
    T("GetRate", h, text);
    T("SetRate(2.0) stopped", set_rate(rc, false, 2.0f));
    flush_sink("SetRate(2.0) stopped", s1);
    flush_order("SetRate(2.0) stopped");
    T("SetRate(thin, 2.0)", set_rate(rc, true, 2.0f));
    h = get_rate(alloc(4), text);
    T("GetRate after thin", h, text);
    T("SetRate(0)", set_rate(rc, false, 0.0f));
    flush_sink("SetRate(0)", s1);
    flush_order("SetRate(0)");
    T("SetRate(-1)", set_rate(rc, false, -1.0f));
    T("SetRate(1e6)", set_rate(rc, false, 1e6f));
    h = get_rate(alloc(4), text);
    T("GetRate after 1e6", h, text);
    T("SetRate(1.0)", set_rate(rc, false, 1.0f));
    flush_sink("rates while stopped", s1);
    flush_order("rates while stopped");
    T("GetRate(NULL, NULL)", hr(MfIface::RateControl, rc, 4, {0, 0}));
    h = get_rate(0, text);
    T("GetRate(NULL thin)", h, text);
    (void)start(c, 0);
    flush_sink("start for rate", s1);
    flush_order("start for rate");
    T("SetRate(2.0) running", set_rate(rc, false, 2.0f));
    flush_sink("SetRate(2.0) running", s1);
    flush_order("SetRate(2.0) running");
    {
        const i64 a0 = get_time(c);
        const i64 w0 = static_cast<i64>(mgr.services().now_100ns());
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const i64 a1 = get_time(c);
        const i64 w1 = static_cast<i64>(mgr.services().now_100ns());
        const double slope = static_cast<double>(a1 - a0) / static_cast<double>(w1 - w0);
        F("GetTime slope at 2.0", slope > 1.8 && slope < 2.2 ? "x2" : "other");
    }
    T("SetRate(-1) running", set_rate(rc, false, -1.0f));
    {
        const i64 a0 = get_time(c);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const i64 a1 = get_time(c);
        F("GetTime direction at -1", a1 < a0 ? "backward" : a1 == a0 ? "frozen" : "forward");
    }
    flush_sink("SetRate(-1) running", s1);
    flush_order("SetRate(-1) running");
    T("SetRate(0) running", set_rate(rc, false, 0.0f));
    {
        const i64 a0 = get_time(c);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        const i64 a1 = get_time(c);
        F("GetTime at rate 0", a1 == a0 ? "frozen" : "moving");
    }
    flush_sink("SetRate(0) running", s1);
    flush_order("SetRate(0) running");
    (void)C(c, Pause);
    T("SetRate(1.5) paused", set_rate(rc, false, 1.5f));
    flush_sink("SetRate(1.5) paused", s1);
    flush_order("SetRate(1.5) paused");
    (void)C(c, Stop);
    (void)set_rate(rc, false, 1.0f);
    flush_sink("stop after rates", s1);
    flush_order("stop after rates");
    {
        Sink& bad = sink("bad");
        bad.fail = E_FAIL_HR;
        (void)C(c, RemoveClockStateSink, {s2.cell});
        (void)C(c, AddClockStateSink, {bad.cell});
        (void)C(c, AddClockStateSink, {s2.cell});
        flush_sink("added bad", s1);
        flush_order("added bad");
        T("Start with failing sink", start(c, 0));
        state_row(c, "after Start with failing sink");
        flush_order("Start with failing sink");
        T("Pause with failing sink", C(c, Pause));
        state_row(c, "after Pause with failing sink");
        flush_order("Pause with failing sink");
        T("Start(CURRENT) with failing sink", start(c, kCurrent));
        flush_order("Start(CURRENT) with failing sink");
        T("SetRate with failing sink", set_rate(rc, false, 2.0f));
        flush_order("SetRate with failing sink");
        (void)set_rate(rc, false, 1.0f);
        flush_order("SetRate back");
        T("Stop with failing sink", C(c, Stop));
        state_row(c, "after Stop with failing sink");
        flush_order("Stop with failing sink");
        T("RemoveClockStateSink bad", C(c, RemoveClockStateSink, {bad.cell}));
        T("bad refcount after remove", S_OK_HR, std::to_string(refs_of(bad.cell)));
        flush_sink("bad", bad);
    }
    T("RemoveClockStateSink s1 (added twice)", C(c, RemoveClockStateSink, {s1.cell}));
    T("s1 refcount after one remove", S_OK_HR, std::to_string(refs_of(s1.cell)));
    T("RemoveClockStateSink s1 again", C(c, RemoveClockStateSink, {s1.cell}));
    (void)start(c, 0);
    flush_sink("start after removing s1", s1);
    flush_order("start after removing s1");
    const GuestAddr ts2 = new_ts();
    T("SetTimeSource while running", C(c, SetTimeSource, {ts2}));
    state_row(c, "after SetTimeSource while running");
    flush_order("SetTimeSource while running");
    {
        const GuestAddr o = out_ptr();
        const u32 gh = C(c, GetTimeSource, {o});
        T("GetTimeSource after running set", gh, rd_ptr(o) == ts2 ? "same" : "other");
        rel(static_cast<GuestAddr>(rd_ptr(o)));
    }
    (void)C(c, Stop);
    flush_order("stop before set");
    T("SetTimeSource(ts2) stopped", C(c, SetTimeSource, {ts2}));
    flush_order("SetTimeSource stopped");
    const GuestAddr sd = cell(c, ms::IID_IMFShutdown);
    fill(out, 8, 0xCC);
    T("GetShutdownStatus before", hr(MfIface::Shutdown, sd, 4, {out}), rd32(out) == 0xCCCCCCCCu ? "unchanged" : std::to_string(rd32(out)));
    T("Shutdown", hr(MfIface::Shutdown, sd, 3));
    T("GetShutdownStatus after", hr(MfIface::Shutdown, sd, 4, {out}), std::to_string(rd32(out)));
    T("Shutdown twice", hr(MfIface::Shutdown, sd, 3));
    flush_order("Shutdown");
    state_row(c, "after Shutdown");
    T("after Shutdown Start", start(c, 0));
    flush_order("after Shutdown Start");
    T("after Shutdown Stop", C(c, Stop));
    flush_order("after Shutdown Stop");
    T("after Shutdown Pause", C(c, Pause));
    flush_order("after Shutdown Pause");
    T("after Shutdown SetTimeSource", C(c, SetTimeSource, {ts}));
    flush_order("after Shutdown SetTimeSource");
    {
        const GuestAddr o = alloc(8);
        (void)memory.write_u64(o, 0);
        T("after Shutdown GetTimeSource", C(c, GetTimeSource, {o}), rd_ptr(o) ? "set" : "null");
        rel(static_cast<GuestAddr>(rd_ptr(o)));
    }
    T("after Shutdown AddClockStateSink", C(c, AddClockStateSink, {s1.cell}));
    flush_order("after Shutdown AddClockStateSink");
    T("after Shutdown RemoveClockStateSink", C(c, RemoveClockStateSink, {s2.cell}));
    flush_order("after Shutdown RemoveClockStateSink");
    T("after Shutdown GetClockCharacteristics", C(c, GetClockCharacteristics, {out}), std::to_string(rd32(out)));
    T("after Shutdown GetContinuityKey", C(c, GetContinuityKey, {out}), std::to_string(rd32(out)));
    {
        const GuestAddr ct = alloc(16);
        T("after Shutdown GetCorrelatedTime", C(c, GetCorrelatedTime, {0, ct, ct + 8}));
        T("after Shutdown GetProperties", C(c, GetProperties, {alloc(48)}));
    }
    const GuestAddr tm = cell(c, ms::IID_IMFTimer);
    {
        const GuestAddr cb = make_fake({MfObjectTable::iid(MfIface::AsyncCallback)});
        std::vector<u64> a{0};
        push64(a, 1000);
        a.insert(a.end(), {cb, 0, alloc(8)});
        T("after Shutdown SetTimer", hr(MfIface::Timer, tm, 3, a));
    }
    T("after Shutdown SetRate", set_rate(rc, false, 1.0f));
    T("after Shutdown GetRate", hr(MfIface::RateControl, rc, 4, {alloc(4), alloc(4)}));
    // "after Shutdown rest order: s1.OnClockStop(>0)" is not replayed: no
    // call in that stretch (characteristics, continuity key, correlated
    // time, properties, SetTimer refused, SetRate(1) at rate 1, GetRate)
    // explains a second OnClockStop on Windows; Vitreo notifies the
    // SetRate as at every other rate change.
    settle();
    {
        std::lock_guard<std::mutex> lock(order_mutex);
        order.clear();
    }
    T("s2 refcount after clock Shutdown", S_OK_HR, std::to_string(refs_of(s2.cell)));
    T("ts refcount after clock Shutdown", S_OK_HR, std::to_string(refs_of(ts2)));
    for (GuestAddr p : {rc, sd, tm}) rel(p);
    clock_obj.reset();
    rel(c);
    T("s2 refcount after clock Release", S_OK_HR, std::to_string(refs_of(s2.cell)));
    rel(ts);
    rel(ts2);
}

/// == Clock rows after the main sequence: AddClockStateSink in each state,
/// rate 0 after rate 1, and a guest time source.
TEST_P(MfClockTest, ClockExtraRowsReplay) {
    sec = "Clock";
    {
        const GuestAddr c = new_clock(), ts = new_ts();
        Sink& a = sink("a");
        Sink& b = sink("b");
        Sink& d = sink("d");
        Sink& e = sink("e");
        (void)C(c, SetTimeSource, {ts});
        const GuestAddr rc = cell(c, ms::IID_IMFRateControl);
        (void)start(c, 30000000);
        flush_order("extra start");
        T("AddClockStateSink while running", C(c, AddClockStateSink, {a.cell}));
        flush_order("AddClockStateSink while running");
        (void)C(c, Pause);
        flush_order("extra pause");
        T("AddClockStateSink while paused", C(c, AddClockStateSink, {b.cell}));
        flush_order("AddClockStateSink while paused");
        (void)set_rate(rc, false, 2.0f);
        flush_order("extra rate 2 paused");
        T("AddClockStateSink while paused at rate 2", C(c, AddClockStateSink, {d.cell}));
        flush_order("AddClockStateSink while paused at rate 2");
        (void)C(c, Stop);
        flush_order("extra stop");
        T("AddClockStateSink while stopped at rate 2", C(c, AddClockStateSink, {e.cell}));
        flush_order("AddClockStateSink while stopped at rate 2");
        (void)set_rate(rc, false, 1.0f);
        (void)start(c, 0);
        flush_order("extra restart");
        (void)set_rate(rc, false, 0.0f);
        flush_order("extra rate 0");
        const i64 t0 = get_time(c);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        const i64 t1 = get_time(c);
        F("GetTime at rate 0 after rate 1", t1 > t0 ? "forward" : t1 == t0 ? "frozen" : "backward");
        {
            const GuestAddr pt = alloc(4), pr = alloc(4);
            const u32 h = hr(MfIface::RateControl, rc, 4, {pt, pr});
            T("GetRate after rate 0", h, "thin " + std::to_string(rd32(pt)) + " rate " + g_fmt(float_of(rd32(pr))));
        }
        (void)C(c, Stop);
        flush_order("extra stop 2");
        for (Sink* s : {&a, &b, &d, &e}) (void)C(c, RemoveClockStateSink, {s->cell});
        rel(rc);
        clock_obj.reset();
        rel(c);
        rel(ts);
    }
    // The guest time source (the probe's ProbeTs).
    const GuestAddr pts = make_fake({ms::IID_IMFPresentationTimeSource, ms::IID_IMFClock});
    const GuestAddr ptss = make_fake({ms::IID_IMFClockStateSink});
    Sink tsink;
    tsink.name = "ts";
    {
        auto& f = fake(pts);
        f.slots[0] = [this, pts, ptss](Marshaler& m, const u64* a, usize) -> u32 {
            const MfGuid iid = m.read_struct<MfGuid>(static_cast<GuestAddr>(a[1])).value();
            GuestAddr give = 0;
            if (iid == kIID_IUnknown || iid == ms::IID_IMFPresentationTimeSource || iid == ms::IID_IMFClock) give = pts;
            if (iid == ms::IID_IMFClockStateSink) {
                give = ptss;
                fake(ptss).refs++;
                std::lock_guard<std::mutex> lock(order_mutex);
                if (!order.empty()) order += ",";
                order += "ts.QI(IMFClockStateSink)";
            }
            (void)m.write_ptr(static_cast<GuestAddr>(a[2]), give);
            if (!give) return E_NOINTERFACE_HR;
            if (give == pts) fake(pts).refs++;
            return S_OK_HR;
        };
        const auto note = [this](const std::string& call) {
            std::lock_guard<std::mutex> lock(order_mutex);
            if (!order.empty()) order += ",";
            order += call;
        };
        f.slots[3] = [note](Marshaler& m, const u64* a, usize) -> u32 {
            note("ts.GetClockCharacteristics()");
            return m.write_u32(static_cast<GuestAddr>(a[1]), 2).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[4] = [this](Marshaler& m, const u64* a, usize) -> u32 {
            (void)m.write_u64(static_cast<GuestAddr>(a[2]), 7777777);
            return m.write_u64(static_cast<GuestAddr>(a[3]), mgr.services().now_100ns()).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[5] = [note](Marshaler& m, const u64* a, usize) -> u32 {
            note("ts.GetContinuityKey()");
            return m.write_u32(static_cast<GuestAddr>(a[1]), 5).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[6] = [note](Marshaler& m, const u64* a, usize) -> u32 {
            note("ts.GetState()");
            return m.write_u32(static_cast<GuestAddr>(a[2]), 1).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[7] = [note](Marshaler& m, const u64* a, usize) -> u32 {
            note("ts.GetProperties()");
            const GuestAddr p = static_cast<GuestAddr>(a[1]);
            for (u32 i = 0; i < 48; i += 4) (void)m.write_u32(p + i, 0);
            (void)m.write_u64(p + 32, 1000);
            (void)m.write_u32(p + 40, 7);
            return m.write_u32(p + 44, 3).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        // (The probe's time source is one object; here its IMFClockStateSink
        // is a second fake with its own count.)
        auto& g = fake(ptss);
        g.slots[3] = [this, note](Marshaler&, const u64* a, usize) -> u32 {
            note("ts.OnClockStart(" + sys_text(arg64(a, 1)) + "," + off_text(arg64(a, 2)) + ")");
            return S_OK_HR;
        };
        g.slots[4] = [note](Marshaler&, const u64*, usize) -> u32 { note("ts.OnClockStop()"); return S_OK_HR; };
        g.slots[5] = [note](Marshaler&, const u64*, usize) -> u32 { note("ts.OnClockPause()"); return S_OK_HR; };
        g.slots[6] = [note](Marshaler&, const u64*, usize) -> u32 { note("ts.OnClockRestart()"); return S_OK_HR; };
        g.slots[7] = [this, note](Marshaler&, const u64* a, usize) -> u32 {
            const float r = float_of(static_cast<u32>(is64 ? a[2] : a[3]));
            note("ts.OnClockSetRate(" + g_fmt(r) + ")");
            return r == 3.0f ? ms::kMF_E_UNSUPPORTED_RATE : S_OK_HR;
        };
    }
    const GuestAddr c = new_clock();
    const GuestAddr rc = cell(c, ms::IID_IMFRateControl);
    Sink& s = sink("s");
    (void)C(c, AddClockStateSink, {s.cell});
    T("SetTimeSource(guest)", C(c, SetTimeSource, {pts}));
    flush_order("SetTimeSource(guest)");
    T("guest time source refcount after SetTimeSource", S_OK_HR, std::to_string(fake(pts).refs));
    const GuestAddr out = out_ptr();
    T("guest ts GetClockCharacteristics", C(c, GetClockCharacteristics, {out}), std::to_string(rd32(out)));
    flush_order("guest ts GetClockCharacteristics");
    T("guest ts GetContinuityKey", C(c, GetContinuityKey, {out}), std::to_string(rd32(out)));
    flush_order("guest ts GetContinuityKey");
    {
        const GuestAddr p = alloc(48);
        fill(p, 48, 0xCC);
        const u32 h = C(c, GetProperties, {p});
        T("guest ts GetProperties", h, "freq " + std::to_string(rd64(p + 32)) + " tol " + std::to_string(rd32(p + 40)) +
                                        " jitter " + std::to_string(rd32(p + 44)));
    }
    flush_order("guest ts GetProperties");
    T("guest ts clock GetState", C(c, GetState, {0, out}), state_name(rd32(out)));
    flush_order("guest ts GetState");
    u32 h = 0;
    i64 t = get_time(c, &h);
    T("guest ts GetTime before start", h, std::to_string(t));
    T("guest ts Start(0)", start(c, 0));
    flush_order("guest ts Start(0)");
    t = get_time(c, &h);
    T("guest ts GetTime running", h, std::to_string(t));
    {
        const GuestAddr ct = alloc(16);
        h = C(c, GetCorrelatedTime, {0, ct, ct + 8});
        T("guest ts GetCorrelatedTime clock", h, std::to_string(static_cast<i64>(rd64(ct))));
    }
    T("guest ts SetRate(2)", set_rate(rc, false, 2.0f));
    flush_order("guest ts SetRate(2)");
    T("guest ts SetRate(3) refused by the time source", set_rate(rc, false, 3.0f));
    flush_order("guest ts SetRate(3)");
    {
        const GuestAddr pt = alloc(4), pr = alloc(4);
        h = hr(MfIface::RateControl, rc, 4, {pt, pr});
        char b[96];
        std::snprintf(b, sizeof b, "guest ts GetRate after refused rate -> %08x rate %s", h, g_fmt(float_of(rd32(pr))).c_str());
        EXPECT_TRUE(has_line(b)) << b;
    }
    T("guest ts Pause", C(c, Pause));
    flush_order("guest ts Pause");
    t = get_time(c, &h);
    T("guest ts GetTime paused", h, std::to_string(t));
    T("guest ts Start(CURRENT) from paused", start(c, kCurrent));
    flush_order("guest ts Start(CURRENT)");
    T("guest ts Stop", C(c, Stop));
    flush_order("guest ts Stop");
    t = get_time(c, &h);
    T("guest ts GetTime stopped", h, std::to_string(t));
    T("guest time source refcount before Shutdown", S_OK_HR, std::to_string(fake(pts).refs));
    {
        const GuestAddr sd = cell(c, ms::IID_IMFShutdown);
        (void)hr(MfIface::Shutdown, sd, 3);
        rel(sd);
    }
    flush_order("guest ts Shutdown");
    T("guest time source refcount after Shutdown", S_OK_HR, std::to_string(fake(pts).refs));
    rel(rc);
    clock_obj.reset();
    rel(c);
    T("guest time source refcount after clock Release", S_OK_HR, std::to_string(fake(pts).refs));
    flush_sink("guest ts", s);
}

// ----------------------------------------------------------------- timers

TEST_P(MfClockTest, TimerRowsReplay) {
    sec = "Clock timers";
    struct Fired {
        std::mutex mu;
        int count{0};
        u32 status{0};
        u64 at{0};
        i64 clock_at{0};
        std::thread::id tid;
    };
    const GuestAddr c = new_clock();
    const GuestAddr ts = new_ts();
    const GuestAddr tm = cell(c, ms::IID_IMFTimer);
    const auto new_cb = [this, c](std::shared_ptr<Fired> f) {
        const GuestAddr cb = make_fake({MfObjectTable::iid(MfIface::AsyncCallback)});
        fake(cb).slots[3] = [](Marshaler&, const u64*, usize) -> u32 { return E_NOTIMPL_HR; };
        fake(cb).slots[4] = [this, f, c](Marshaler& m, const u64* a, usize) -> u32 {
            const GuestAddr result = static_cast<GuestAddr>(a[1]);
            u32 st = 0;
            (void)mgr.async().status_of(m, result);
            st = mgr.async().status_of(m, result);
            i64 now = 0;
            if (clock_obj) (void)clock_obj->host_time(m, now);
            std::lock_guard<std::mutex> lock(f->mu);
            f->count++;
            f->status = st;
            f->at = mgr.services().now_100ns();
            f->clock_at = now;
            f->tid = std::this_thread::get_id();
            (void)c;
            return S_OK_HR;
        };
        return cb;
    };
    const auto set_timer = [&](u32 flags, i64 when, GuestAddr cb, GuestAddr key_out) {
        std::vector<u64> a{flags};
        push64(a, static_cast<u64>(when));
        a.insert(a.end(), {cb, 0, key_out});
        return hr(MfIface::Timer, tm, 3, a);
    };
    const auto fired_within = [&](const std::shared_ptr<Fired>& f, int ms) {
        return eventually([&] { std::lock_guard<std::mutex> l(f->mu); return f->count > 0; }, ms) ? "yes" : "no";
    };
    const auto key_text = [&](GuestAddr k) { return rd_ptr(k) ? std::string("key") : std::string("null"); };
    // The probe printed each callback's status as it ran; their order is the
    // recording's "timer callback status ..." lines.
    std::vector<std::string> statuses;
    const auto note_status = [&](const std::shared_ptr<Fired>& f) {
        std::lock_guard<std::mutex> l(f->mu);
        if (f->count) {
            char b[96];
            std::snprintf(b, sizeof b, "timer callback status %08x state 80004003 null object 80004003 null", f->status);
            statuses.push_back(b);
        }
    };
    {
        auto f = std::make_shared<Fired>();
        const GuestAddr k = out_ptr();
        T("SetTimer no time source", set_timer(0, 0, new_cb(f), k), key_text(k));
        F("no time source fires within 1s", fired_within(f, 1000));
        T("CancelTimer no time source", hr(MfIface::Timer, tm, 4, {rd_ptr(k)}));
        rel(static_cast<GuestAddr>(rd_ptr(k)));
    }
    (void)C(c, SetTimeSource, {ts});
    auto f2 = std::make_shared<Fired>();
    {
        const GuestAddr k = out_ptr();
        T("SetTimer(flags 2)", set_timer(2, 0, new_cb(f2), k));
        rel(static_cast<GuestAddr>(rd_ptr(k)));
    }
    {
        auto f = std::make_shared<Fired>();
        const GuestAddr k = out_ptr();
        T("SetTimer absolute 100ms stopped", set_timer(0, 1000000, new_cb(f), k), key_text(k));
        F("stopped absolute fires within 500ms", fired_within(f, 500));
        (void)start(c, 0);
        F("stopped absolute fires after Start", fired_within(f, 1000));
        EXPECT_TRUE(eventually([&] { std::lock_guard<std::mutex> l(f2->mu); return f2->count > 0; }));
        note_status(f2);
        note_status(f);
        F("callback thread", f->tid != std::this_thread::get_id() ? "different" : "same");
        F("fired clock time >= 100ms", f->clock_at >= 1000000 ? "yes" : "no");
        T("CancelTimer after firing", hr(MfIface::Timer, tm, 4, {rd_ptr(k)}));
        T("CancelTimer twice", hr(MfIface::Timer, tm, 4, {rd_ptr(k)}));
        rel(static_cast<GuestAddr>(rd_ptr(k)));
    }
    (void)C(c, Stop);
    {
        auto f = std::make_shared<Fired>();
        const GuestAddr k = out_ptr();
        T("SetTimer relative 100ms stopped", set_timer(ms::kMFTIMER_RELATIVE, 1000000, new_cb(f), k), key_text(k));
        F("stopped relative fires within 500ms", fired_within(f, 500));
        (void)start(c, 0);
        F("stopped relative fires after Start", fired_within(f, 1000));
        note_status(f);
        rel(static_cast<GuestAddr>(rd_ptr(k)));
    }
    {
        auto f = std::make_shared<Fired>();
        const GuestAddr k = out_ptr();
        const i64 now = get_time(c);
        T("SetTimer absolute +200ms running", set_timer(0, now + 2000000, new_cb(f), k), key_text(k));
        F("running absolute fires within 100ms", fired_within(f, 100));
        F("running absolute fires within 1s", fired_within(f, 1000));
        note_status(f);
        rel(static_cast<GuestAddr>(rd_ptr(k)));
    }
    {
        auto f = std::make_shared<Fired>();
        const GuestAddr k = out_ptr();
        T("SetTimer absolute in the past running", set_timer(0, 0, new_cb(f), k), key_text(k));
        F("past fires within 200ms", fired_within(f, 200));
        note_status(f);
        rel(static_cast<GuestAddr>(rd_ptr(k)));
    }
    {
        auto f = std::make_shared<Fired>();
        const GuestAddr k = out_ptr();
        const u64 w0 = mgr.services().now_100ns();
        T("SetTimer relative 150ms running", set_timer(ms::kMFTIMER_RELATIVE, 1500000, new_cb(f), k), key_text(k));
        F("relative 150ms fires within 1s", fired_within(f, 1000));
        F("relative 150ms fired after >=140ms", f->at - w0 >= 1400000 ? "yes" : "no");
        note_status(f);
        rel(static_cast<GuestAddr>(rd_ptr(k)));
    }
    {
        auto f = std::make_shared<Fired>();
        const GuestAddr k = out_ptr();
        (void)set_timer(ms::kMFTIMER_RELATIVE, 3000000, new_cb(f), k);
        T("CancelTimer before firing", hr(MfIface::Timer, tm, 4, {rd_ptr(k)}));
        F("cancelled fires within 600ms", fired_within(f, 600));
        T("CancelTimer cancelled twice", hr(MfIface::Timer, tm, 4, {rd_ptr(k)}));
        rel(static_cast<GuestAddr>(rd_ptr(k)));
    }
    {
        auto f = std::make_shared<Fired>();
        T("SetTimer(NULL key out)", set_timer(ms::kMFTIMER_RELATIVE, 500000, new_cb(f), 0));
        F("NULL key timer fires", fired_within(f, 1000));
        note_status(f);
    }
    {
        auto f = std::make_shared<Fired>();
        const GuestAddr k = out_ptr();
        const i64 now = get_time(c);
        (void)set_timer(0, now + 1500000, new_cb(f), k);
        (void)C(c, Pause);
        F("absolute across pause fires while paused (400ms)", fired_within(f, 400));
        (void)start(c, kCurrent);
        F("absolute across pause fires after resume", fired_within(f, 1000));
        note_status(f);
        rel(static_cast<GuestAddr>(rd_ptr(k)));
    }
    {
        auto f = std::make_shared<Fired>();
        const GuestAddr k = out_ptr();
        const u64 w0 = mgr.services().now_100ns();
        (void)set_timer(ms::kMFTIMER_RELATIVE, 2000000, new_cb(f), k);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        (void)C(c, Pause);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        (void)start(c, kCurrent);
        F("relative across pause fires", fired_within(f, 1500));
        const i64 msv = static_cast<i64>(f->at - w0) / 10000;
        F("relative across pause wall ms", msv >= 450 && msv < 700 ? "pause excluded" : msv >= 150 && msv < 400 ? "pause included" : std::to_string(msv));
        note_status(f);
        rel(static_cast<GuestAddr>(rd_ptr(k)));
    }
    {
        const GuestAddr rc = cell(c, ms::IID_IMFRateControl);
        auto f = std::make_shared<Fired>();
        const GuestAddr k = out_ptr();
        (void)set_rate(rc, false, 2.0f);
        const i64 now = get_time(c);
        const u64 w0 = mgr.services().now_100ns();
        (void)set_timer(0, now + 4000000, new_cb(f), k);
        F("timer at rate 2 fires", fired_within(f, 2000));
        const i64 msv = static_cast<i64>(f->at - w0) / 10000;
        F("timer at rate 2 wall ms", msv >= 160 && msv <= 240 ? "half" : msv >= 320 && msv <= 480 ? "full" : std::to_string(msv));
        note_status(f);
        (void)set_rate(rc, false, 1.0f);
        rel(static_cast<GuestAddr>(rd_ptr(k)));
        rel(rc);
    }
    {
        auto f = std::make_shared<Fired>();
        const GuestAddr k = out_ptr();
        (void)set_timer(ms::kMFTIMER_RELATIVE, 3000000, new_cb(f), k);
        T("Stop with pending timer", C(c, Stop));
        F("pending at Stop fires within 600ms", fired_within(f, 600));
        note_status(f);
        (void)start(c, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        {
            std::lock_guard<std::mutex> l(f->mu);
            F("pending at Stop fires after restart", f->count > 1 ? "yes" : "no");
        }
        T("CancelTimer after Stop", hr(MfIface::Timer, tm, 4, {rd_ptr(k)}));
        rel(static_cast<GuestAddr>(rd_ptr(k)));
    }
    {
        auto f = std::make_shared<Fired>();
        const GuestAddr k = out_ptr();
        (void)set_timer(ms::kMFTIMER_RELATIVE, 3000000, new_cb(f), k);
        const GuestAddr sd = cell(c, ms::IID_IMFShutdown);
        T("Shutdown with pending timer", hr(MfIface::Shutdown, sd, 3));
        F("pending at Shutdown fires within 600ms", fired_within(f, 600));
        note_status(f);
        T("CancelTimer after Shutdown", hr(MfIface::Timer, tm, 4, {rd_ptr(k)}));
        rel(static_cast<GuestAddr>(rd_ptr(k)));
        rel(sd);
    }
    // The callback statuses, in the recorded order.
    std::vector<std::string> recorded;
    for (const auto& l : rec.section(sec)) if (l.rfind("timer callback status", 0) == 0) recorded.push_back(l);
    EXPECT_EQ(statuses, recorded);
    rel(tm);
    clock_obj.reset();
    rel(c);
    // Argument errors on a clock of their own.
    {
        const GuestAddr c2 = new_clock();
        (void)C(c2, SetTimeSource, {ts});
        const GuestAddr tm2 = cell(c2, ms::IID_IMFTimer);
        (void)start(c2, 0);
        (void)hr(MfIface::Timer, tm2, 4, {0});
        EXPECT_TRUE(pending_av());  // recorded "CancelTimer(NULL): exception c0000005"
        clear_pending();
        const GuestAddr k = out_ptr();
        std::vector<u64> a{ms::kMFTIMER_RELATIVE};
        push64(a, 10000000);
        a.insert(a.end(), {0, 0, k});
        T("SetTimer(NULL callback)", hr(MfIface::Timer, tm2, 3, a));
        T("CancelTimer(NULL callback timer)", hr(MfIface::Timer, tm2, 4, {rd_ptr(k)}));
        rel(static_cast<GuestAddr>(rd_ptr(k)));
        rel(tm2);
        clock_obj.reset();
        rel(c2);
    }
    rel(ts);
}

// ----------------------------------------------------------------- system time source

TEST_P(MfClockTest, SystemTimeSourceRowsReplay) {
    sec = "System time source";
    // Virtual time: the probe's sleeps become steps.
    std::atomic<u64> now{50'000'000'000ull};
    mgr.services().now_100ns = [&now] { return now.load(); };
    T("MFCreateSystemTimeSource(NULL)", mf_create_system_time_source(mgr, marshaler, 0));
    const GuestAddr ts = new_ts();
    T("MFCreateSystemTimeSource", S_OK_HR);
    const auto Q = [&](const MfGuid& iid, const std::string& name) {
        const auto [h, p] = qi(MfIface::PresentationTimeSource, ts, iid);
        T("time source QI " + name, h);
        rel(p);
    };
    Q(ms::IID_IMFPresentationTimeSource, "{7ff12cce-f76f-41c2-863b-1666c8e5e139}");
    Q(ms::IID_IMFClock, "IID_IMFClock");
    Q(ms::IID_IMFClockStateSink, "IID_IMFClockStateSink");
    Q(ms::IID_IMFShutdown, "IID_IMFShutdown");
    Q(ms::IID_IMFRateControl, "IID_IMFRateControl");
    Q(ms::IID_IMFPresentationClock, "IID_IMFPresentationClock");
    Q(ms::IID_IMFGetService, "IID_IMFGetService");
    Q(kIID_IMarshal, "{00000003-0000-0000-c000-000000000046}");
    const auto P = [&](u32 slot, std::vector<u64> a = {}) { return hr(MfIface::PresentationTimeSource, ts, slot, std::move(a)); };
    const GuestAddr out = out_ptr();
    T("GetClockCharacteristics", P(3, {out}), std::to_string(rd32(out)));
    {
        const GuestAddr p = alloc(48);
        const u32 h = P(7, {p});
        char b[160];
        std::snprintf(b, sizeof b, "GetProperties -> %08x corr %llu id GUID_NULL flags %u freq %llu tol %u jitter %u", h,
                      static_cast<unsigned long long>(rd64(p)), rd32(p + 24), static_cast<unsigned long long>(rd64(p + 32)),
                      rd32(p + 40), rd32(p + 44));
        EXPECT_TRUE(has_line(b)) << b;
    }
    T("GetContinuityKey", P(5, {out}), std::to_string(rd32(out)));
    T("fresh GetState", P(6, {0, out}), state_name(rd32(out)));
    const GuestAddr ct = alloc(16);
    fill(ct, 16, 0xCC);
    T("fresh GetCorrelatedTime", P(4, {0, ct, ct + 8}), rd64(ct) == 0 ? "0" : "nonzero");
    T("GetCorrelatedTime(NULL)", P(4, {0, 0, ct + 8}));
    {
        const GuestAddr o = out_ptr();
        const u32 h = P(8, {o});
        const GuestAddr u = static_cast<GuestAddr>(rd_ptr(o));
        T("GetUnderlyingClock", h, u == ts ? "same" : "other");
        T("underlying GetClockCharacteristics", hr(MfIface::PresentationTimeSource, u, 3, {out}), std::to_string(rd32(out)));
        (void)hr(MfIface::PresentationTimeSource, u, 4, {0, ct, ct + 8});
        F("underlying GetCorrelatedTime", rd64(ct) == rd64(ct + 8) ? "clock==system" : "other");
        T("underlying GetState", hr(MfIface::PresentationTimeSource, u, 6, {0, out}), state_name(rd32(out)));
        rel(u);
    }
    const auto [qh, sink] = qi(MfIface::PresentationTimeSource, ts, ms::IID_IMFClockStateSink);
    ASSERT_EQ(qh, S_OK_HR);
    const auto S = [&](u32 slot, i64 sys, i64 extra, float rate = 0.0f) {
        std::vector<u64> a;
        push64(a, static_cast<u64>(sys));
        if (slot == 3) push64(a, static_cast<u64>(extra));
        if (slot == 7) {
            cpu.sse.xmm[2].u32_[0] = bits_of(rate);
            a.push_back(bits_of(rate));
        }
        return hr(MfIface::ClockStateSink, sink, slot, a);
    };
    const auto state = [&] {
        (void)P(6, {0, out});
        return state_name(rd32(out));
    };
    const auto corr = [&](i64& c, i64& s) {
        const u32 h = P(4, {0, ct, ct + 8});
        c = static_cast<i64>(rd64(ct));
        s = static_cast<i64>(rd64(ct + 8));
        return h;
    };
    i64 c0 = 0, s0 = 0, c1 = 0, s1v = 0;
    const i64 w = static_cast<i64>(now.load());
    T("OnClockStart(now, 5s)", S(3, w, 50000000));
    F("state after OnClockStart", state());
    now += 1234567;
    u32 h = corr(c0, s0);
    F("running correlated time", h == 0 && c0 == 50000000 + (s0 - w) ? "offset+elapsed" : std::to_string(c0));
    F("running system time vs MFGetSystemTime", static_cast<i64>(now.load()) - s0 < 10000000 ? "equal" : "offset");
    T("OnClockStart(now, CURRENT) running", S(3, static_cast<i64>(now.load()), kCurrent));
    (void)corr(c0, s0);
    F("after Start(CURRENT) running", c0 >= 50000000 && c0 < 60000000 ? "continues" : std::to_string(c0));
    T("OnClockPause", S(5, static_cast<i64>(now.load()), 0));
    F("state after OnClockPause", state());
    (void)corr(c0, s0);
    now += 400000;
    (void)corr(c1, s1v);
    F("paused correlated time frozen", c0 == c1 ? "yes" : "no");
    T("OnClockPause twice", S(5, static_cast<i64>(now.load()), 0));
    T("OnClockRestart", S(6, static_cast<i64>(now.load()), 0));
    F("state after OnClockRestart", state());
    T("OnClockRestart running", S(6, static_cast<i64>(now.load()), 0));
    T("OnClockSetRate(2)", S(7, static_cast<i64>(now.load()), 0, 2.0f));
    (void)corr(c0, s0);
    now += 2000000;
    (void)corr(c1, s1v);
    {
        const double slope = static_cast<double>(c1 - c0) / static_cast<double>(s1v - s0);
        F("time source slope at rate 2", slope > 1.8 && slope < 2.2 ? "x2" : slope > 0.9 && slope < 1.1 ? "x1" : "other");
    }
    T("OnClockSetRate(-1)", S(7, static_cast<i64>(now.load()), 0, -1.0f));
    T("OnClockSetRate(0)", S(7, static_cast<i64>(now.load()), 0, 0.0f));
    (void)S(7, static_cast<i64>(now.load()), 0, 1.0f);
    T("OnClockStop", S(4, static_cast<i64>(now.load()), 0));
    F("state after OnClockStop", state());
    h = corr(c0, s0);
    T("stopped correlated time", h, c0 == 0 ? "0" : "nonzero");
    T("OnClockStop twice", S(4, static_cast<i64>(now.load()), 0));
    T("OnClockPause from stopped", S(5, static_cast<i64>(now.load()), 0));
    F("state after OnClockPause from stopped", state());
    T("OnClockRestart from stopped", S(6, static_cast<i64>(now.load()), 0));
    F("state after OnClockRestart from stopped", state());
    T("OnClockStart(0, 0)", S(3, 0, 0));
    h = corr(c0, s0);
    T("correlated after OnClockStart(0 systime)", h, c0 < 10000000 && c0 >= 0 ? "small" : "large");
    (void)S(4, static_cast<i64>(now.load()), 0);
    T("GetContinuityKey after transitions", P(5, {out}), std::to_string(rd32(out)));
    rel(sink);
    rel(ts);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

// ----------------------------------------------------------------- properties

/// Virtual time: run 1 s, SetRate(2), run 1 s -> the clock reads 3 s (the
/// time stays continuous at the change; Learn "Presentation Clock").
TEST_P(MfClockTest, RateChangeKeepsTimeContinuous) {
    std::atomic<u64> now{10'000'000'000ull};
    mgr.services().now_100ns = [&now] { return now.load(); };
    const GuestAddr c = new_clock(), ts = new_ts();
    const GuestAddr rc = cell(c, ms::IID_IMFRateControl);
    ASSERT_EQ(C(c, SetTimeSource, {ts}), S_OK_HR);
    ASSERT_EQ(start(c, 0), S_OK_HR);
    now += 10'000'000;
    EXPECT_EQ(get_time(c), 10'000'000);
    ASSERT_EQ(set_rate(rc, false, 2.0f), S_OK_HR);
    EXPECT_EQ(get_time(c), 10'000'000);
    now += 10'000'000;
    EXPECT_NEAR(static_cast<double>(get_time(c)), 30'000'000.0, 1.0);
    ASSERT_EQ(C(c, Pause), S_OK_HR);
    now += 50'000'000;
    EXPECT_NEAR(static_cast<double>(get_time(c)), 30'000'000.0, 1.0);
    ASSERT_EQ(start(c, kCurrent), S_OK_HR);
    now += 5'000'000;
    EXPECT_NEAR(static_cast<double>(get_time(c)), 40'000'000.0, 1.0);
    rel(rc);
    clock_obj.reset();
    rel(c);
    rel(ts);
}

/// A guest state sink sees hnsSystemTime and the offset as two stack slots
/// each on x86 (one register on x64) and the rate's float bits in its own
/// slot (XMM on x64 through the callback path).
TEST_P(MfClockTest, GuestSinksSeeArgumentsOnBothAbis) {
    std::atomic<u64> now{0x0000000123456789ull};
    mgr.services().now_100ns = [&now] { return now.load(); };
    const GuestAddr c = new_clock(), ts = new_ts();
    const GuestAddr rc = cell(c, ms::IID_IMFRateControl);
    const GuestAddr s = make_fake({ms::IID_IMFClockStateSink});
    std::mutex mu;
    std::vector<std::vector<u64>> seen;
    for (u32 slot : {3u, 7u}) {
        fake(s).slots[slot] = [&, slot](Marshaler&, const u64* a, usize n) -> u32 {
            std::lock_guard<std::mutex> l(mu);
            std::vector<u64> v{slot};
            v.insert(v.end(), a + 1, a + n);
            seen.push_back(v);
            return S_OK_HR;
        };
    }
    ASSERT_EQ(C(c, SetTimeSource, {ts}), S_OK_HR);
    ASSERT_EQ(C(c, AddClockStateSink, {s}), S_OK_HR);
    ASSERT_EQ(start(c, 0x0000000200000003ll), S_OK_HR);
    ASSERT_EQ(set_rate(rc, false, 1.5f), S_OK_HR);
    ASSERT_TRUE(eventually([&] { std::lock_guard<std::mutex> l(mu); return seen.size() == 2; }));
    if (is64) {
        EXPECT_EQ(seen[0], (std::vector<u64>{3, 0x0000000123456789ull, 0x0000000200000003ull}));
        EXPECT_EQ(seen[1], (std::vector<u64>{7, 0x0000000123456789ull, bits_of(1.5f)}));
    } else {
        EXPECT_EQ(seen[0], (std::vector<u64>{3, 0x23456789u, 0x1u, 0x3u, 0x2u}));
        EXPECT_EQ(seen[1], (std::vector<u64>{7, 0x23456789u, 0x1u, bits_of(1.5f)}));
    }
    (void)C(c, RemoveClockStateSink, {s});
    rel(rc);
    clock_obj.reset();
    rel(c);
    rel(ts);
}

/// Recorded: a timer pending at Shutdown completes with
/// MF_E_TIMER_ORPHANED ("pending at Shutdown fires within 600ms: yes",
/// "timer callback status c00d36db"), never with S_OK, and SetTimer is
/// MF_E_SHUTDOWN afterwards; nothing calls the callback after the clock's
/// final release.
TEST_P(MfClockTest, ShutdownCancelsTimers) {
    const GuestAddr c = new_clock(), ts = new_ts();
    const GuestAddr tm = cell(c, ms::IID_IMFTimer), sd = cell(c, ms::IID_IMFShutdown);
    ASSERT_EQ(C(c, SetTimeSource, {ts}), S_OK_HR);
    ASSERT_EQ(start(c, 0), S_OK_HR);
    std::atomic<int> calls{0};
    std::atomic<u32> status{0};
    const GuestAddr cb = make_fake({MfObjectTable::iid(MfIface::AsyncCallback)});
    fake(cb).slots[4] = [&](Marshaler& m, const u64* a, usize) -> u32 {
        status = mgr.async().status_of(m, static_cast<GuestAddr>(a[1]));
        calls++;
        return S_OK_HR;
    };
    std::vector<u64> a{ms::kMFTIMER_RELATIVE};
    push64(a, 2'000'000);
    a.insert(a.end(), {cb, 0, 0});
    ASSERT_EQ(hr(MfIface::Timer, tm, 3, a), S_OK_HR);
    ASSERT_EQ(hr(MfIface::Shutdown, sd, 3), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return calls.load() == 1; }));
    EXPECT_EQ(status.load(), ms::kMF_E_TIMER_ORPHANED);
    EXPECT_EQ(hr(MfIface::Timer, tm, 3, a), ms::kMF_E_SHUTDOWN);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(calls.load(), 1);
    rel(tm);
    rel(sd);
    clock_obj.reset();
    rel(c);
    rel(ts);
    EXPECT_EQ(fake(cb).calls_after_free, 0u);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfClockTest, ShutdownObjectRowsReplay) {
    sec = "Small exports";
    T("MFShutdownObject(NULL)", mf_shutdown_object(mgr, marshaler, 0));
    const GuestAddr c = new_clock();
    T("MFShutdownObject(clock)", mf_shutdown_object(mgr, marshaler, c));
    const GuestAddr sd = cell(c, ms::IID_IMFShutdown);
    const GuestAddr out = out_ptr();
    T("clock GetShutdownStatus after MFShutdownObject", hr(MfIface::Shutdown, sd, 4, {out}), std::to_string(rd32(out)));
    T("MFShutdownObject(clock) twice", mf_shutdown_object(mgr, marshaler, c));
    const GuestAddr t = out_ptr();
    ASSERT_EQ(mgr.create_object(marshaler, MfIface::MediaType, t), S_OK_HR);
    T("MFShutdownObject(object without IMFShutdown)", mf_shutdown_object(mgr, marshaler, static_cast<GuestAddr>(rd_ptr(t))));
    rel(static_cast<GuestAddr>(rd_ptr(t)));
    const GuestAddr topo = out_ptr();
    ASSERT_EQ(mf_create_topology(mgr, marshaler, topo), S_OK_HR);
    T("MFShutdownObject(topology)", mf_shutdown_object(mgr, marshaler, static_cast<GuestAddr>(rd_ptr(topo))));
    rel(static_cast<GuestAddr>(rd_ptr(topo)));
    rel(sd);
    clock_obj.reset();
    rel(c);
}

INSTANTIATE_TEST_SUITE_P(, MfClockTest, ::testing::Bool(), bits_name);

// The same aggregation over ole32's real free-threaded marshaler (plan pass
// 27 item 5): MfPlatServices::create_free_threaded_marshaler calls ole32's
// CoCreateFreeThreadedMarshaler export, and every call between the two
// (the clock asking the inner unknown for IMarshal, IMarshal's IUnknown
// methods delegating to the clock, the clock's final release) runs through
// the registered thunks. Contract: Learn CoCreateFreeThreadedMarshaler (the
// object is the controlling unknown; the marshaler is aggregated), Learn
// IMarshal::GetUnmarshalClass (the free-threaded marshaler's in-process
// CLSID_InProcFreeMarshaler, objidl.h {0000033A-0000-0000-C000-000000000046}),
// Learn "Aggregation" (IUnknown of any interface is the outer object's).
class MfClockRealFtmTest : public MfClockTest {
protected:
    void SetUp() override {
        MfClockTest::SetUp();
        ASSERT_TRUE(memory.map_region(ComCoreManager::COM_SCRATCH_BASE, 0x20000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(thunks.register_dll("ole32.dll", create_com_core_thunks(com)).is_ok());
        com.set_thunk_registry(&thunks);
        com.set_guest_call([this](GuestAddr fn, const u64* a, usize n, bool is64_) -> u64 { return run_thunk(fn, a, n, is64_); });
        auto& sv = mgr.runtime().services;
        auto prev = sv.vtable_call;
        sv.vtable_call = [this, prev](Marshaler& m, GuestAddr punk, u32 slot, const u64* a, usize n) -> u32 {
            bool ours = mgr.table().find(punk).has_value();
            {
                std::lock_guard<std::mutex> lock(fake_mutex);
                ours = ours || fakes.count(punk) != 0;
            }
            if (ours) return prev(m, punk, slot, a, n);
            // An ole32 object: its vtable's thunk, as the guest calls it.
            const GuestAddr vt = static_cast<GuestAddr>(m.read_ptr(punk).value_or(0));
            const GuestAddr fn = vt ? static_cast<GuestAddr>(m.read_ptr(vt + slot * (m.cpu_is_64bit() ? 8u : 4u)).value_or(0)) : 0;
            return static_cast<u32>(run_thunk(fn, a, n, m.cpu_is_64bit()));
        };
        auto ftm = thunks.get_thunk_address("ole32.dll", "CoCreateFreeThreadedMarshaler");
        ASSERT_TRUE(ftm.is_ok());
        const GuestAddr ftm_fn = ftm.value();
        sv.create_free_threaded_marshaler = [this, ftm_fn](Marshaler& m, GuestAddr outer, GuestAddr out) -> u32 {
            ++ftm_calls;
            const u64 a[2] = {outer, out};
            return static_cast<u32>(run_thunk(ftm_fn, a, 2, m.cpu_is_64bit()));
        };
    }
    /// The handler registered at @p fn on a fresh CPU of the caller's
    /// bitness with @p a as its arguments; its EAX / RAX.
    u64 run_thunk(GuestAddr fn, const u64* a, usize n, bool is64_) {
        auto h = thunks.resolve_handler(fn);
        if (h.is_err()) {
            ADD_FAILURE() << "no thunk at 0x" << std::hex << fn;
            return E_NOTIMPL_HR;
        }
        cpu::CpuState c;
        if (is64_) c.init_long_mode(); else c.init_protected_mode();
        c.gpr.rsp = alloc(0x1000) + 0xF00;
        Marshaler tm(memory);
        tm.attach_cpu(c);
        place_args_on(c, std::vector<u64>(a, a + n));
        (*h.value())(tm);
        return is64_ ? c.gpr.rax : (c.gpr.rax & 0xFFFFFFFFu);
    }
    ComCoreManager com;
    u32 ftm_calls{0};
};

TEST_P(MfClockRealFtmTest, MarshalAggregatesOle32FreeThreadedMarshaler) {
    const MfGuid kIidMarshal = kIID_IMarshal;
    const MfGuid kClsidInProcFreeMarshaler = mf_guid(0x33a, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46);
    const GuestAddr c = new_clock();
    const auto [h1, m1] = qi(MfIface::PresentationClock, c, kIidMarshal);
    ASSERT_EQ(h1, S_OK_HR);
    ASSERT_NE(m1, 0u);
    EXPECT_FALSE(mgr.table().find(m1).has_value());  // ole32's IMarshal, not an MF cell
    const auto [h2, m2] = qi(MfIface::PresentationClock, c, kIidMarshal);
    EXPECT_EQ(h2, S_OK_HR);
    EXPECT_EQ(m2, m1);
    EXPECT_EQ(ftm_calls, 1u);  // one marshaler per clock
    // IMarshal's QueryInterface(IUnknown) is the clock's IUnknown (ole32
    // delegates to the controlling unknown); QueryInterface(IMFClock) too.
    const auto [hu, unk] = qi(MfIface::PresentationClock, c, kIID_IUnknown);
    ASSERT_EQ(hu, S_OK_HR);
    GuestAddr o = out_ptr();
    EXPECT_EQ(mgr.runtime().query(marshaler, m1, put_guid(kIID_IUnknown), o), S_OK_HR);
    EXPECT_EQ(rd_ptr(o), unk);
    rel(static_cast<GuestAddr>(rd_ptr(o)));
    o = out_ptr();
    EXPECT_EQ(mgr.runtime().query(marshaler, m1, put_guid(ms::IID_IMFClock), o), S_OK_HR);
    EXPECT_TRUE(mgr.table().find(static_cast<GuestAddr>(rd_ptr(o))).has_value());
    rel(static_cast<GuestAddr>(rd_ptr(o)));
    rel(unk);
    // GetUnmarshalClass(IID_IUnknown, pv, MSHCTX_INPROC, NULL, MSHLFLAGS_NORMAL, &clsid).
    const GuestAddr cid = alloc(16);
    fill(cid, 16, 0xCC);
    {
        const std::vector<u64> a = {m1, put_guid(kIID_IUnknown), c, 3, 0, 0, cid};
        EXPECT_EQ(mgr.runtime().call(marshaler, m1, 3, a.data(), a.size()), S_OK_HR);
        MfGuid got{};
        ASSERT_TRUE(MfAttributeStore::read_guid(marshaler, cid, got));
        EXPECT_EQ(got, kClsidInProcFreeMarshaler);
    }
    // IMarshal's AddRef / Release go to the clock: two more pointers held,
    // then both released, the clock still alive.
    rel(m1);
    rel(m2);
    EXPECT_EQ(refs_of(c), 1u);
    rel(c);
    // A new clock makes its own marshaler.
    const GuestAddr c2 = new_clock();
    const auto [h3, m3] = qi(MfIface::PresentationClock, c2, kIidMarshal);
    EXPECT_EQ(h3, S_OK_HR);
    EXPECT_NE(m3, 0u);
    EXPECT_EQ(ftm_calls, 2u);
    rel(m3);
    rel(c2);
}
INSTANTIATE_TEST_SUITE_P(, MfClockRealFtmTest, ::testing::Bool(), bits_name);


} // namespace
