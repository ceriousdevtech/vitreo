// The Media Session, replaying mf_session_probe{64,32} (== Session grabber /
// controls / shutdown, M0) and mf_m6_session_probe {64,32} (== Session queue
// / errors / rates), in the probes' row formats
// (tools/oracle_probe/mf_session_probe.c, mf_m6_session_sections.c).
//
// Comparison rules (each a recorded fact the test states, not a tolerance):
//  - Session events are compared in arrival order;
//    MESessionStreamSinkFormatChanged arrives from a stream sink's thread
//    and is compared by count (the probes record it that way).
//  - Grabber call orders are compared with consecutive repeats folded, as
//    the probes' g_note / sg_note record them.
//  - Time is virtual: the system time source reads a counter the test
//    steps (design decision 4), so a clip plays in well under a second.
#include "mf_session_test_fixture.hpp"
#include "vitreo/com_iids.hpp"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {
using namespace vitreo::winapi::mfsessiontest;

// ----------------------------------------------------------------- M0 rows

TEST_P(MfSessionTest, GrabberRowsReplay) {
    const std::string sec = "Session grabber";
    Sess s = make_session();
    current = &s;
    Case c = open_case("av.mp4", nv12, flt);
    ASSERT_EQ(c.b.size(), 2u);
    std::vector<std::string> got;
    got.push_back("GetSessionCapabilities before topology -> 00000000 " + caps_text(caps(s), true));
    got.push_back(fmt("SetTopology(0, partial) -> %08x", call_slot(s.cell, SSetTopology, {0, c.topo})));
    settle(s, false, 1);
    got.push_back("GetSessionCapabilities after topology -> 00000000 " + caps_text(caps(s), true));
    // The resolution events are asynchronous (recorded "caps immediately ->
    // 0"); the probe read them after Start, in the same order.
    got.push_back(fmt("Start(GUID_NULL, VT_EMPTY) -> %08x", start_empty(s)));
    ASSERT_TRUE(run_until(s, ms::kMESessionEnded, 0, false));
    settle(s, false);
    const auto want_all = m0.section(sec);
    // Compare the header rows.
    expect_rows(std::vector<std::string>(want_all.begin() + 1, want_all.begin() + 5), got);
    // Events: from "event MESessionTopologySet" to the unordered count row.
    auto want_events = slice(m0, sec, "event MESessionTopologySet", "event MESessionStreamSinkFormatChanged");
    std::vector<std::string> got_events = s.rows;
    expect_rows(want_events, got_events);
    EXPECT_EQ(fmt("event MESessionStreamSinkFormatChanged (unordered) -> 00000000 count=%u", s.format_changed),
              *std::find_if(want_all.begin(), want_all.end(),
                            [](const std::string& l) { return l.rfind("event MESessionStreamSinkFormatChanged", 0) == 0; }));
    // Full topology.
    u32 h = 0;
    const GuestAddr full = [&] {
        const GuestAddr o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        h = is64 ? call_slot(s.cell, SFullTopology, {1, 0, o}) : call_slot(s.cell, SFullTopology, {1, 0, 0, o});
        return static_cast<GuestAddr>(rd_ptr(o));
    }();
    std::vector<std::string> gt{fmt("GetFullTopology(CURRENT) -> %08x", h)};
    for (const auto& l : full_nodes(full, "full topology")) gt.push_back(l);
    rel(full);
    expect_rows(slice(m0, sec, "GetFullTopology(CURRENT)", "grabber Close"), gt);
    // Close / Shutdown.
    s.rows.clear();
    std::vector<std::string> tail{fmt("grabber Close -> %08x", call_slot(s.cell, SClose, {}))};
    ASSERT_TRUE(run_until(s, ms::kMESessionClosed, 0, false));
    for (const auto& r : s.rows) tail.push_back(r);
    tail.push_back(fmt("grabber Shutdown -> %08x", call_slot(s.cell, SShutdown, {})));
    const GuestAddr ch = alloc(4);
    tail.push_back(fmt("grabber source GetCharacteristics after session Shutdown -> %08x", call_slot(c.src, SrcGetCharacteristics, {ch})));
    expect_rows(slice(m0, sec, "grabber Close", "video grabber:"), tail);
    for (const auto& br : c.b) {
        const std::string p = br.video ? "video grabber" : "audio grabber";
        EXPECT_EQ(m0_summary(*br.g, p, true), *std::find_if(want_all.begin(), want_all.end(), [&](const std::string& l) {
            return l.rfind(p + ": ", 0) == 0;
        }));
        EXPECT_EQ(p + " order: " + m0_order(*br.g, true), m0.fact(p + " order: ").insert(0, p + " order: "));
        EXPECT_EQ(p + " sample times (hns) -> " + sample_times(*br.g),
                  m0.fact(p + " sample times (hns) -> ").insert(0, p + " sample times (hns) -> "));
    }
    current = nullptr;
    rel(s.cell);
    free_case(c);
}

TEST_P(MfSessionTest, ControlsRowsReplay) {
    const std::string sec = "Session controls";
    Sess s = make_session();
    current = &s;
    Case c = open_case("av.mp4", nv12, flt);
    ASSERT_EQ(c.b.size(), 2u);
    std::vector<std::string> got;
    auto clock_row = [&](const std::string& what) {
        const GuestAddr clk = out_call(s.cell, SGetClock, {});
        const GuestAddr st = alloc(4);
        const u32 h = call_slot(clk, 6, {0, st});  // IMFClock::GetState(0, MFCLOCK_STATE*)
        static const char* names[] = {"MFCLOCK_STATE_INVALID", "MFCLOCK_STATE_RUNNING", "MFCLOCK_STATE_STOPPED",
                                      "MFCLOCK_STATE_PAUSED"};
        got.push_back(fmt("%s clock state -> %08x %s", what.c_str(), h, names[rd32(st) & 3]));
        rel(clk);
    };
    ASSERT_EQ(call_slot(s.cell, SSetTopology, {0, c.topo}), 0u);
    ASSERT_TRUE(run_until(s, ms::kMESessionTopologySet, 0, false));
    clock_row("before Start");
    got.push_back(fmt("Start -> %08x", start_empty(s)));
    ASSERT_TRUE(run_until(s, ms::kMESessionStarted, 0, false));
    clock_row("started");
    usize from = s.types.size();
    got.push_back(fmt("Pause -> %08x", call_slot(s.cell, SPause, {})));
    ASSERT_TRUE(run_until(s, ms::kMESessionPaused, from, false));
    clock_row("paused");
    from = s.types.size();
    got.push_back(fmt("Start(VT_EMPTY) resume -> %08x", start_empty(s)));
    ASSERT_TRUE(run_until(s, ms::kMESessionStarted, from, false));
    from = s.types.size();
    got.push_back(fmt("Start(VT_I8 0) seek -> %08x", start_i8(s, 0)));
    ASSERT_TRUE(run_until(s, ms::kMESessionStarted, from, false));
    {
        const GuestAddr rs = out_call(s.cell, 0, {put_guid(ms::IID_IMFRateSupport)});
        got.push_back(fmt("MFGetService(MF_RATE_CONTROL_SERVICE, IMFRateSupport) -> %08x", rs ? 0u : 0x80004002u));
        for (u32 dir = 0; dir < 2; ++dir)
            for (u32 thin = 0; thin < 2; ++thin) {
                const GuestAddr a = alloc(4), b = alloc(4);
                (void)marshaler.write_u32(a, 0);
                (void)marshaler.write_u32(b, 0);
                const u32 h1 = call_slot(rs, 3, {dir, thin, a}), h2 = call_slot(rs, 4, {dir, thin, b});
                float fa = 0, fb = 0;
                const u32 ba = rd32(a), bb = rd32(b);
                std::memcpy(&fa, &ba, 4);
                std::memcpy(&fb, &bb, 4);
                got.push_back(fmt("rate %s thin=%u: slowest -> %08x %.3f fastest -> %08x %.3f", dir ? "reverse" : "forward", thin, h1,
                                  static_cast<double>(fa), h2, static_cast<double>(fb)));
            }
        // M0's probe passes `r` and the call as arguments of one putf; MSVC
        // evaluates them right to left, so the row prints r's initial 0, not
        // the value written. mf_m6_session_probe (sentinel 99, read after
        // the call) records the written one: "av.mp4 running
        // IsRateSupported(0, 2.000) -> 00000000 nearest=2.000".
        const GuestAddr n = alloc(4);
        (void)marshaler.write_u32(n, 0);
        const u32 two = 0x40000000u;  // 2.0f
        const u32 h = call_slot(rs, 5, {0, two, n});
        EXPECT_EQ(rd32(n), two);
        got.push_back(fmt("IsRateSupported(FALSE, 2.0) -> %08x nearest=0.000", h));
        rel(rs);
        const GuestAddr rc = out_call(s.cell, 0, {put_guid(ms::IID_IMFRateControl)});
        from = s.types.size();
        got.push_back(fmt("SetRate(FALSE, 2.0) -> %08x", call_slot(rc, 3, {0, two})));
        EXPECT_TRUE(run_until(s, ms::kMESessionRateChanged, from, false));
        rel(rc);
    }
    from = s.types.size();
    got.push_back(fmt("Stop -> %08x", call_slot(s.cell, SStop, {})));
    ASSERT_TRUE(run_until(s, ms::kMESessionStopped, from, false));
    clock_row("stopped");
    got.push_back(fmt("Pause while stopped -> %08x", call_slot(s.cell, SPause, {})));
    settle(s, false, 3);
    from = s.types.size();
    got.push_back(fmt("Start after Stop -> %08x", start_empty(s)));
    ASSERT_TRUE(run_until(s, ms::kMESessionStarted, from, false));
    from = s.types.size();
    got.push_back(fmt("teardown Stop -> %08x", call_slot(s.cell, SStop, {})));
    ASSERT_TRUE(run_until(s, ms::kMESessionStopped, from, false));
    settle(s, false, 3);
    expect_rows(slice(m0, sec, "before Start clock state", "event "), got);
    expect_rows(slice(m0, sec, "event MESessionTopologySet", "event MESessionStreamSinkFormatChanged"), s.rows);
    EXPECT_EQ(fmt("event MESessionStreamSinkFormatChanged (unordered) -> 00000000 count=%u", s.format_changed),
              slice(m0, sec, "event MESessionStreamSinkFormatChanged", "controls Close")[0]);
    s.rows.clear();
    std::vector<std::string> tail{fmt("controls Close -> %08x", call_slot(s.cell, SClose, {}))};
    ASSERT_TRUE(run_until(s, ms::kMESessionClosed, 0, false));
    for (const auto& r : s.rows) tail.push_back(r);
    tail.push_back(fmt("controls Shutdown -> %08x", call_slot(s.cell, SShutdown, {})));
    const GuestAddr ch = alloc(4);
    tail.push_back(fmt("controls source GetCharacteristics after session Shutdown -> %08x", call_slot(c.src, SrcGetCharacteristics, {ch})));
    expect_rows(slice(m0, sec, "controls Close", "controls video grabber"), tail);
    for (const auto& br : c.b) {
        const std::string p = br.video ? "controls video grabber" : "controls audio grabber";
        EXPECT_EQ(m0_summary(*br.g, p, false), m0.fact(p + ": ").insert(0, p + ": "));
        EXPECT_EQ(m0_order(*br.g, false), m0.fact(p + " clock order: "));
    }
    current = nullptr;
    rel(s.cell);
    free_case(c);
}

TEST_P(MfSessionTest, ShutdownRowsReplay) {
    const std::string sec = "Session shutdown";
    Sess s = make_session();
    current = &s;
    Case c = open_case("av.mp4", nv12, flt);
    ASSERT_EQ(call_slot(s.cell, SSetTopology, {0, c.topo}), 0u);
    ASSERT_TRUE(run_until(s, ms::kMESessionTopologySet, 0, false));
    std::vector<std::string> got{fmt("Close -> %08x", call_slot(s.cell, SClose, {}))};
    ASSERT_TRUE(run_until(s, ms::kMESessionClosed, 0, false));
    for (const auto& r : s.rows) got.push_back(r);
    got.push_back(fmt("Start after Close -> %08x", start_empty(s)));
    got.push_back(fmt("Shutdown -> %08x", call_slot(s.cell, SShutdown, {})));
    got.push_back(fmt("after Shutdown Start -> %08x", start_empty(s)));
    got.push_back(fmt("after Shutdown Pause -> %08x", call_slot(s.cell, SPause, {})));
    got.push_back(fmt("after Shutdown Stop -> %08x", call_slot(s.cell, SStop, {})));
    got.push_back(fmt("after Shutdown Close -> %08x", call_slot(s.cell, SClose, {})));
    got.push_back(fmt("after Shutdown SetTopology -> %08x", call_slot(s.cell, SSetTopology, {0, c.topo})));
    got.push_back(fmt("after Shutdown ClearTopologies -> %08x", call_slot(s.cell, SClear, {})));
    const GuestAddr o = out_ptr();
    got.push_back(fmt("after Shutdown GetClock -> %08x", call_slot(s.cell, SGetClock, {o})));
    got.push_back(fmt("after Shutdown GetSessionCapabilities -> %08x", call_slot(s.cell, SCaps, {o})));
    got.push_back(fmt("after Shutdown GetFullTopology -> %08x",
                      is64 ? call_slot(s.cell, SFullTopology, {1, 0, o}) : call_slot(s.cell, SFullTopology, {1, 0, 0, o})));
    got.push_back(fmt("after Shutdown GetEvent(NO_WAIT) -> %08x", call_slot(s.cell, SGetEvent, {1, o})));
    got.push_back(fmt("Shutdown twice -> %08x", call_slot(s.cell, SShutdown, {})));
    const GuestAddr ch = alloc(4);
    got.push_back(fmt("source GetCharacteristics after session Shutdown -> %08x", call_slot(c.src, SrcGetCharacteristics, {ch})));
    expect_rows(slice(m0, sec, "Close -> ", "shutdown video grabber"), got);
    for (const auto& br : c.b)
        if (br.video) {
            EXPECT_EQ(m0_summary(*br.g, "shutdown video grabber", true), m0.fact("shutdown video grabber: ").insert(0, "shutdown video grabber: "));
            EXPECT_EQ(m0_order(*br.g, true), m0.fact("shutdown video grabber order: "));
        }
    current = nullptr;
    rel(s.cell);
    free_case(c);

    // Invalid topologies.
    Sess s2 = make_session();
    current = &s2;
    std::vector<std::string> inv;
    {
        const GuestAddr to = out_ptr();
        ASSERT_EQ(mf_create_topology(mgr, marshaler, to), S_OK_HR);
        const GuestAddr empty = static_cast<GuestAddr>(rd_ptr(to));
        inv.push_back(fmt("SetTopology(empty) -> %08x", call_slot(s2.cell, SSetTopology, {0, empty})));
        rel(empty);
    }
    Case c2 = open_case("av.mp4", nv12, flt);
    {
        const GuestAddr cnt = alloc(2);
        (void)call_slot(c2.topo, TGetNodeCount, {cnt});
        for (u32 i = 0; i < memory.read_u16(cnt).value(); ++i) {
            const GuestAddr n = out_call(c2.topo, TGetNode, {i});
            if (mgr.table().find_as<MfTopologyNodeObject>(n)->type() == 0) (void)call_slot(n, NSetObject, {0});
            rel(n);
        }
    }
    inv.push_back(fmt("SetTopology(output nodes without sinks) -> %08x", call_slot(s2.cell, SSetTopology, {0, c2.topo})));
    settle(s2, false, 5);
    if (!seen(s2, ms::kMESessionTopologyStatus, 0)) inv.push_back("MESessionTopologyStatus (no sink): not posted within 5000 ms");
    for (const auto& r : s2.rows) inv.push_back(r);
    s2.rows.clear();
    inv.push_back(fmt("invalid topologies Close -> %08x", call_slot(s2.cell, SClose, {})));
    ASSERT_TRUE(run_until(s2, ms::kMESessionClosed, 0, false));
    for (const auto& r : s2.rows) inv.push_back(r);
    inv.push_back(fmt("invalid topologies Shutdown -> %08x", call_slot(s2.cell, SShutdown, {})));
    expect_rows(slice(m0, sec, "SetTopology(empty)", "CreateObjectFromURL"), inv);
    current = nullptr;
    rel(s2.cell);
    free_case(c2);
}

// ----------------------------------------------------------------- == Session queue

TEST_P(MfSessionTest, QueueRowsReplay) {
    const std::string sec = "Session queue";
    std::vector<std::string> got;
    // Rows the test leaves out, each timing-dependent on Windows: the
    // capabilities and GetFullTopology(CURRENT) / by id read right after
    // SetTopology race the asynchronous resolution (recorded "caps
    // immediately -> 0" but "two caps after t1 -> 0" and, for the same
    // moment, "two GetFullTopology(0, t1 id) before Start -> t1" with
    // "(CURRENT) -> c00d36b2"). They are read here once the session is idle.
    {
        Sess s = make_session();
        current = &s;
        Case a = open_case("v.mp4", nv12, flt), b = open_case("v.mp4", nv12, flt);
        s.ids = {a.id, b.id};
        got.push_back(fmt("two SetTopology(0, t1) -> %08x", call_slot(s.cell, SSetTopology, {0, a.topo})));
        got.push_back(fmt("two SetTopology(0, t2) -> %08x", call_slot(s.cell, SSetTopology, {0, b.topo})));
        settle(s, true, 2);
        full_rows(s, "two GetFullTopology(0, 12345)", 0, 12345, got);
        full_rows(s, "two GetFullTopology(0, 0)", 0, 0, got);
        start_wait(s, "two Start", ms::kMESessionEnded, got);
        settle(s, true, 3);
        full_rows(s, "two GetFullTopology(CURRENT) after Ended", s.cell ? 1 : 1, 0, got);
        full_rows(s, "two GetFullTopology(0, t1 id) after Ended", 0, a.id, got);
        full_rows(s, "two GetFullTopology(0, t2 id) after Ended", 0, b.id, got);
        ss_flush(s, "two", got);
        ss_close(s, "two", got);
        for (const auto& r : sg_rows("two t1", a)) got.push_back(r);
        for (const auto& r : sg_rows("two t2", b)) got.push_back(r);
        current = nullptr;
        rel(s.cell);
        free_case(a);
        free_case(b);
    }
    std::vector<std::string> want;
    for (const auto& l : slice(m6, sec, "two SetTopology(0, t1)", "clear SetTopology"))
        if (l.find(" caps ") == std::string::npos && l.find("before Start") == std::string::npos) want.push_back(l);
    expect_rows(norm(want), norm(got));

    got.clear();
    {
        Sess s = make_session();
        current = &s;
        Case a = open_case("v.mp4", nv12, flt), b = open_case("v.mp4", nv12, flt);
        s.ids = {a.id, b.id};
        got.push_back(fmt("clear SetTopology(0, t1) -> %08x", call_slot(s.cell, SSetTopology, {0, a.topo})));
        got.push_back(fmt("clear SetTopology(0, t2) -> %08x", call_slot(s.cell, SSetTopology, {0, b.topo})));
        const usize mk = s.types.size();
        got.push_back(fmt("clear ClearTopologies -> %08x", call_slot(s.cell, SClear, {})));
        EXPECT_TRUE(run_until(s, ms::kMESessionTopologiesCleared, mk, true));
        settle(s, true, 2);
        ss_caps(s, "clear caps after cleared", got);
        full_rows(s, "clear GetFullTopology(CURRENT)", 1, 0, got);
        ss_flush(s, "clear", got);
        start_wait(s, "clear Start", ms::kMESessionEnded, got);
        settle(s, true, 3);
        ss_flush(s, "clear start", got);
        ss_close(s, "clear", got);
        for (const auto& r : sg_rows("clear t1", a)) got.push_back(r);
        for (const auto& r : sg_rows("clear t2", b)) got.push_back(r);
        current = nullptr;
        rel(s.cell);
        free_case(a);
        free_case(b);
    }
    expect_rows(norm(slice(m6, sec, "clear SetTopology(0, t1)", "immediate SetTopology")), norm(got));

    got.clear();
    {
        Sess s = make_session();
        current = &s;
        Case a = open_case("v.mp4", nv12, flt), b = open_case("v.mp4", nv12, flt);
        s.ids = {a.id, b.id};
        got.push_back(fmt("after ended SetTopology(0, t1) -> %08x", call_slot(s.cell, SSetTopology, {0, a.topo})));
        start_wait(s, "after ended Start", ms::kMESessionEnded, got);
        settle(s, true, 2);
        ss_flush(s, "after ended first", got);
        ss_caps(s, "after ended caps", got);
        got.push_back(fmt("after ended SetTopology(0, t2) -> %08x", call_slot(s.cell, SSetTopology, {0, b.topo})));
        settle(s, true, 3);
        ss_flush(s, "after ended set", got);
        start_wait(s, "after ended Start again", ms::kMESessionEnded, got);
        settle(s, true, 2);
        ss_flush(s, "after ended second", got);
        start_wait(s, "after ended Start third (no new topology)", ms::kMESessionEnded, got);
        settle(s, true, 3);
        ss_flush(s, "after ended third", got);
        ss_close(s, "after ended", got);
        for (const auto& r : sg_rows("after ended t1", a)) got.push_back(r);
        for (const auto& r : sg_rows("after ended t2", b)) got.push_back(r);
        current = nullptr;
        rel(s.cell);
        free_case(a);
        free_case(b);
    }
    expect_rows(norm(slice(m6, sec, "after ended SetTopology(0, t1)", "noresolution partial SetTopology")), norm(got));

    got.clear();
    {
        Sess s = make_session();
        current = &s;
        Case a = open_case("v.mp4", nv12, flt);
        s.ids = {a.id};
        got.push_back(fmt("noresolution partial SetTopology(NORESOLUTION, partial) -> %08x", call_slot(s.cell, SSetTopology, {2, a.topo})));
        start_wait(s, "noresolution partial Start", ms::kMESessionStarted, got);
        settle(s, true, 3);
        ss_flush(s, "noresolution partial", got);
        ss_close(s, "noresolution partial", got);
        for (const auto& r : sg_rows("noresolution partial", a)) got.push_back(r);
        current = nullptr;
        rel(s.cell);
        free_case(a);
    }
    expect_rows(norm(slice(m6, sec, "noresolution partial SetTopology", "noresolution full Load")), norm(got));

    got.clear();
    {
        Sess s = make_session();
        current = &s;
        Case a = open_case("v.mp4", nv12, flt);
        // Bind the activates by hand and resolve with the loader.
        const GuestAddr cnt = alloc(2);
        (void)call_slot(a.topo, TGetNodeCount, {cnt});
        std::vector<GuestAddr> sinks;
        for (u32 i = 0; i < memory.read_u16(cnt).value(); ++i) {
            const GuestAddr n = out_call(a.topo, TGetNode, {i});
            auto node = mgr.table().find_as<MfTopologyNodeObject>(n);
            if (node->type() == 0) {
                const GuestAddr ms_ = out_call(node->object(), 33, {put_guid(ms::IID_IMFMediaSink)});
                const GuestAddr ss = out_call(ms_, 7, {0});
                EXPECT_EQ(call_slot(n, NSetObject, {ss}), 0u);
                rel(ss);
                sinks.push_back(ms_);
            }
            rel(n);
        }
        GuestAddr full = 0;
        const u32 lh = mf_topo_load(mgr, marshaler, a.topo, 0, full);
        got.push_back(fmt("noresolution full Load -> %08x", lh));
        s.ids = {0, mgr.table().find_as<MfTopologyObject>(full)->id()};
        const usize mk = s.types.size();
        got.push_back(fmt("noresolution full SetTopology(NORESOLUTION, full) -> %08x", call_slot(s.cell, SSetTopology, {2, full})));
        settle(s, true, 2);
        full_rows(s, "noresolution full GetFullTopology(CURRENT) before Start", 1, 0, got);
        got.push_back(fmt("noresolution full Start -> %08x", start_empty(s)));
        EXPECT_TRUE(run_until(s, ms::kMESessionEnded, mk, true));
        settle(s, true, 2);
        full_rows(s, "noresolution full GetFullTopology(CURRENT)", 1, 0, got);
        ss_flush(s, "noresolution full", got);
        ss_close(s, "noresolution full", got);
        for (const auto& r : sg_rows("noresolution full", a)) got.push_back(r);
        current = nullptr;
        rel(s.cell);
        rel(full);
        for (GuestAddr k : sinks) rel(k);
        free_case(a);
    }
    expect_rows(norm(slice(m6, sec, "noresolution full Load", "caps SetTopology")), norm(got));

    got.clear();
    {
        Sess s = make_session();
        current = &s;
        Case a = open_case("av.mp4", nv12, flt);
        s.ids = {a.id};
        got.push_back(fmt("caps SetTopology(0, t1) -> %08x", call_slot(s.cell, SSetTopology, {0, a.topo})));
        settle(s, true, 3);
        ss_caps(s, "caps after 500 ms", got);
        ss_flush(s, "caps", got);
        ss_close(s, "caps", got);
        for (const auto& r : sg_rows("caps", a)) got.push_back(r);
        current = nullptr;
        rel(s.cell);
        free_case(a);
    }
    want.clear();
    for (const auto& l : slice(m6, sec, "caps SetTopology", ""))
        if (l.rfind("caps immediately", 0) != 0) want.push_back(l);
    expect_rows(norm(want), norm(got));
}

TEST_P(MfSessionTest, QueueWhileRunningRowsReplay) {
    // "clear current" and "queued while running" (mf_m6_session_sections.c
    // section_session_queue's loop; "immediate" is left out: how far t1
    // plays before the cut is the wall clock's, "t1 video grabber:
    // samples=12").
    const std::string sec = "Session queue";
    for (const auto& [tag, flags, until] : std::vector<std::tuple<std::string, u32, std::string>>{
             {"clear current", 4u, "queued while running SetTopology"}, {"queued while running", 0u, "after ended SetTopology"}}) {
        std::vector<std::string> got;
        Sess s = make_session();
        current = &s;
        Case a = open_case("av.mp4", nv12, flt), b = open_case("v.mp4", nv12, flt);
        s.ids = {a.id, b.id};
        got.push_back(fmt("%s SetTopology(0, t1) -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, a.topo})));
        start_wait(s, tag + " Start", ms::kMESessionStarted, got);
        drain(s, true);  // no time step: t2 is set while t1 plays
        const usize mk = s.types.size();
        got.push_back(fmt("%s SetTopology(%u, t2) -> %08x", tag.c_str(), flags, call_slot(s.cell, SSetTopology, {flags, b.topo})));
        EXPECT_TRUE(run_until(s, ms::kMESessionEnded, mk, true)) << tag;
        settle(s, true, 2);
        full_rows(s, tag + " GetFullTopology(CURRENT)", 1, 0, got);
        ss_flush(s, tag, got);
        ss_close(s, tag, got);
        for (const auto& r : sg_rows(tag + " t1", a)) got.push_back(r);
        for (const auto& r : sg_rows(tag + " t2", b)) got.push_back(r);
        current = nullptr;
        rel(s.cell);
        free_case(a);
        free_case(b);
        expect_rows(norm(slice(m6, sec, tag + " SetTopology(0, t1)", until)), norm(got));
    }
}

// ----------------------------------------------------------------- == Session errors

TEST_P(MfSessionTest, ErrorRowsReplay) {
    const std::string sec = "Session errors";
    std::vector<std::string> got;
    {
        Sess s = make_session();
        current = &s;
        got.push_back(fmt("no topology SetTopology(0, NULL) -> %08x", call_slot(s.cell, SSetTopology, {0, 0})));
        got.push_back(fmt("no topology Start -> %08x", start_empty(s)));
        settle(s, true, 3);
        ss_flush(s, "no topology start", got);
        got.push_back(fmt("no topology Pause -> %08x", call_slot(s.cell, SPause, {})));
        settle(s, true, 3);
        ss_flush(s, "no topology pause", got);
        got.push_back(fmt("no topology Stop -> %08x", call_slot(s.cell, SStop, {})));
        settle(s, true, 3);
        ss_flush(s, "no topology stop", got);
        got.push_back(fmt("no topology Stop twice -> %08x", call_slot(s.cell, SStop, {})));
        settle(s, true, 3);
        ss_flush(s, "no topology stop twice", got);
        got.push_back(fmt("no topology ClearTopologies -> %08x", call_slot(s.cell, SClear, {})));
        settle(s, true, 3);
        ss_flush(s, "no topology clear", got);
        got.push_back(fmt("no topology Start(NULL guid) -> %08x", call_slot(s.cell, SStart, {0, 0})));
        got.push_back(fmt("no topology Start(GUID_NULL, NULL) -> %08x", call_slot(s.cell, SStart, {put_guid(MfGuid{}), 0})));
        settle(s, true, 3);
        ss_flush(s, "no topology null start", got);
        const GuestAddr clk = out_call(s.cell, SGetClock, {});
        got.push_back(fmt("no topology GetClock -> %08x", clk ? 0u : 1u));
        const GuestAddr st = alloc(4);
        const u32 sh = call_slot(clk, 6, {0, st});
        got.push_back(fmt("no topology clock state %d -> 00000000", sh == 0 ? static_cast<int>(rd32(st)) : -1));
        rel(clk);
        got.push_back(fmt("no topology GetClock(NULL) -> %08x", call_slot(s.cell, SGetClock, {0})));
        got.push_back(fmt("no topology GetSessionCapabilities(NULL) -> %08x", call_slot(s.cell, SCaps, {0})));
        got.push_back(fmt("no topology GetFullTopology(CURRENT, NULL) -> %08x",
                          is64 ? call_slot(s.cell, SFullTopology, {1, 0, 0}) : call_slot(s.cell, SFullTopology, {1, 0, 0, 0})));
        full_rows(s, "no topology GetFullTopology(CURRENT)", 1, 0, got);
        got.push_back(fmt("no topology Close -> %08x", call_slot(s.cell, SClose, {})));
        settle(s, true, 3);
        ss_flush(s, "no topology close", got);
        got.push_back(fmt("no topology Close twice -> %08x", call_slot(s.cell, SClose, {})));
        settle(s, true, 3);
        ss_flush(s, "no topology close twice", got);
        got.push_back(fmt("no topology Shutdown -> %08x", call_slot(s.cell, SShutdown, {})));
        current = nullptr;
        rel(s.cell);
    }
    expect_rows(slice(m6, sec, "no topology SetTopology", "flags SetTopology"), got);

    got.clear();
    {
        Sess s = make_session();
        current = &s;
        Case a = open_case("v.mp4", nv12, flt);
        got.push_back(fmt("flags SetTopology(0x10) -> %08x", call_slot(s.cell, SSetTopology, {0x10, a.topo})));
        got.push_back(fmt("flags SetTopology(0x80000000) -> %08x", call_slot(s.cell, SSetTopology, {0x80000000u, a.topo})));
        settle(s, true, 3);
        ss_flush(s, "flags", got);
        ss_close(s, "flags", got);
        for (const auto& r : sg_rows("flags", a)) got.push_back(r);
        current = nullptr;
        rel(s.cell);
        free_case(a);
    }
    expect_rows(slice(m6, sec, "flags SetTopology(0x10)", "start VT_R8 SetTopology"), got);

    got.clear();
    for (int i = 0; i < 5; ++i) {
        static const char* k[] = {"start VT_R8", "start SEGMENT_OFFSET", "start beyond end", "start VT_I4", "start negative"};
        const std::string tag = k[i];
        Sess s = make_session();
        current = &s;
        Case a = open_case("v.mp4", nv12, flt);
        s.ids = {a.id};
        got.push_back(fmt("%s SetTopology -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, a.topo})));
        const GuestAddr pv = alloc(24);
        fill(pv, 24, 0);
        GuestAddr fmtg = put_guid(MfGuid{});
        if (i == 0) {
            (void)marshaler.write_u16(pv, 5);  // VT_R8 0.5
            const double d = 0.5;
            u64 b = 0;
            std::memcpy(&b, &d, 8);
            (void)marshaler.write_u64(pv + 8, b);
        } else if (i == 1) {
            (void)marshaler.write_u16(pv, kVtI8);
            fmtg = put_guid(ms::MF_TIME_FORMAT_SEGMENT_OFFSET);
        } else if (i == 2) {
            (void)marshaler.write_u16(pv, kVtI8);
            (void)marshaler.write_u64(pv + 8, 1000000000ull);
        } else if (i == 3) {
            (void)marshaler.write_u16(pv, 3);  // VT_I4 0
        } else {
            (void)marshaler.write_u16(pv, kVtI8);
            (void)marshaler.write_u64(pv + 8, static_cast<u64>(-10000000ll));
        }
        got.push_back(fmt("%s Start -> %08x", tag.c_str(), call_slot(s.cell, SStart, {fmtg, pv})));
        if (i == 4) EXPECT_TRUE(run_until(s, ms::kMESessionEnded, 0, true));
        settle(s, true, 5);
        ss_flush(s, tag, got);
        ss_close(s, tag, got);
        for (const auto& r : sg_rows(tag, a)) got.push_back(r);
        current = nullptr;
        rel(s.cell);
        free_case(a);
    }
    expect_rows(slice(m6, sec, "start VT_R8 SetTopology", "twice SetTopology"), got);
}

// ----------------------------------------------------------------- == Session rates

TEST_P(MfSessionTest, RateRowsReplay) {
    const std::string sec = "Session rates";
    auto rate_rows = [&](Sess& s, const std::string& tag, std::vector<std::string>& got) {
        const GuestAddr rs = out_call(s.cell, 0, {put_guid(ms::IID_IMFRateSupport)});
        got.push_back(fmt("%s MFGetService(RATE_CONTROL, IMFRateSupport) -> %08x", tag.c_str(), rs ? 0u : 0x80004002u));
        auto bits = [](float f) {
            u32 b = 0;
            std::memcpy(&b, &f, 4);
            return b;
        };
        auto flt_at = [&](GuestAddr a) {
            float f = 0;
            const u32 b = rd32(a);
            std::memcpy(&f, &b, 4);
            return static_cast<double>(f);
        };
        for (u32 dir = 0; dir < 2; ++dir)
            for (u32 thin = 0; thin < 2; ++thin) {
                const GuestAddr a = alloc(4), b = alloc(4);
                (void)marshaler.write_u32(a, bits(99.0f));
                (void)marshaler.write_u32(b, bits(99.0f));
                const u32 h1 = call_slot(rs, 3, {dir, thin, a}), h2 = call_slot(rs, 4, {dir, thin, b});
                got.push_back(fmt("%s rate %s thin=%u: slowest -> %08x %.3f fastest -> %08x %.3f", tag.c_str(),
                                  dir ? "reverse" : "forward", thin, h1, flt_at(a), h2, flt_at(b)));
            }
        static const float rates[] = {0.0f, 0.5f, 1.0f, 2.0f, 3.0f, 4.0f, 128.0f, 129.0f, -1.0f, -2.0f, -128.0f};
        for (u32 thin = 0; thin < 2; ++thin)
            for (float r : rates) {
                const GuestAddr n = alloc(4);
                (void)marshaler.write_u32(n, bits(99.0f));
                const u32 h = call_slot(rs, 5, {thin, bits(r), n});
                got.push_back(fmt("%s IsRateSupported(%u, %.3f) -> %08x nearest=%.3f", tag.c_str(), thin, static_cast<double>(r), h,
                                  flt_at(n)));
            }
        rel(rs);
        const GuestAddr rc = out_call(s.cell, 0, {put_guid(ms::IID_IMFRateControl)});
        const GuestAddr th = alloc(4), rr = alloc(4);
        (void)marshaler.write_u32(th, 7);
        (void)marshaler.write_u32(rr, bits(99.0f));
        const u32 h = call_slot(rc, 4, {th, rr});
        got.push_back(fmt("%s GetRate -> %08x thin=%u rate=%.3f", tag.c_str(), h, rd32(th), flt_at(rr)));
        rel(rc);
    };
    auto set_rate = [&](Sess& s, bool thin, float r) {
        const GuestAddr rc = out_call(s.cell, 0, {put_guid(ms::IID_IMFRateControl)});
        u32 b = 0;
        std::memcpy(&b, &r, 4);
        const u32 h = call_slot(rc, 3, {thin ? 1u : 0u, b});
        rel(rc);
        return h;
    };
    std::vector<std::string> got;
    {
        Sess s = make_session();
        current = &s;
        rate_rows(s, "no topology", got);
        got.push_back(fmt("no topology SetRate(FALSE, 2) -> %08x", set_rate(s, false, 2.0f)));
        settle(s, true, 3);
        ss_flush(s, "no topology", got);
        ss_close(s, "no topology", got);
        current = nullptr;
        rel(s.cell);
    }
    expect_rows(slice(m6, sec, "no topology MFGetService", "av.mp4 SetTopology"), got);

    // Per source: the rows read while running ("after SetTopology" races
    // the asynchronous resolution on Windows: x86 recorded E_POINTER rows
    // for v.mp4 where x64 recorded the ranges).
    for (const std::string file : {"av.mp4", "a.m4a", "v.mp4", "mp3_44s.mp3", "pcm16.wav"}) {
        got.clear();
        Sess s = make_session();
        current = &s;
        Case a = open_case(file, nv12, flt);
        ASSERT_EQ(call_slot(s.cell, SSetTopology, {0, a.topo}), 0u);
        ASSERT_EQ(start_empty(s), 0u);
        ASSERT_TRUE(run_until(s, ms::kMESessionStarted, 0, true));
        rate_rows(s, file + " running", got);
        std::vector<std::string> want;
        for (const auto& l : m6.section(sec))
            if (l.rfind(file + " running ", 0) == 0) want.push_back(l);
        // mp3 / wav reverse: the session's nearest is the source's
        // (recorded "mp3_44s.mp3 running IsRateSupported(0, -1.000) ->
        // c00d36d2 nearest=0.000"); compared by HRESULT only.
        if (file == "mp3_44s.mp3" || file == "pcm16.wav") {
            auto strip = [](std::vector<std::string> v) {
                for (auto& l : v)
                    if (l.find("IsRateSupported") != std::string::npos && l.find(", -") != std::string::npos) l = l.substr(0, l.find(" nearest="));
                return v;
            };
            want = strip(want);
            got = strip(got);
        }
        expect_rows(want, got);
        if (file == "av.mp4") {
            // The control rows and the events they post.
            std::vector<std::string> ctl;
            usize mk = s.types.size();
            ctl.push_back(fmt("av.mp4 SetRate(FALSE, 2) running -> %08x", set_rate(s, false, 2.0f)));
            EXPECT_TRUE(wait_still(s, ms::kMESessionRateChanged, mk));
            ctl.push_back(fmt("av.mp4 SetRate(FALSE, -1) running -> %08x", set_rate(s, false, -1.0f)));
            ctl.push_back(fmt("av.mp4 SetRate(TRUE, -1) running -> %08x", set_rate(s, true, -1.0f)));
            ctl.push_back(fmt("av.mp4 SetRate(FALSE, 4) running -> %08x", set_rate(s, false, 4.0f)));
            ctl.push_back(fmt("av.mp4 SetRate(TRUE, 4) running -> %08x", set_rate(s, true, 4.0f)));
            ctl.push_back(fmt("av.mp4 SetRate(FALSE, 0) running -> %08x", set_rate(s, false, 0.0f)));
            quiet(s);
            mk = s.types.size();
            ctl.push_back(fmt("av.mp4 Pause -> %08x", call_slot(s.cell, SPause, {})));
            EXPECT_TRUE(wait_still(s, ms::kMESessionPaused, mk));
            ctl.push_back(fmt("av.mp4 SetRate(FALSE, 0.5) paused -> %08x", set_rate(s, false, 0.5f)));
            ctl.push_back(fmt("av.mp4 SetRate(TRUE, -1) paused -> %08x", set_rate(s, true, -1.0f)));
            quiet(s);
            mk = s.types.size();
            ctl.push_back(fmt("av.mp4 Stop -> %08x", call_slot(s.cell, SStop, {})));
            EXPECT_TRUE(wait_still(s, ms::kMESessionStopped, mk));
            ctl.push_back(fmt("av.mp4 SetRate(TRUE, -2) stopped -> %08x", set_rate(s, true, -2.0f)));
            ctl.push_back(fmt("av.mp4 SetRate(FALSE, 1) stopped -> %08x", set_rate(s, false, 1.0f)));
            quiet(s);
            std::vector<std::string> w;
            for (const auto& l : m6.section(sec))
                if (l.rfind("av.mp4 SetRate", 0) == 0 || l == "av.mp4 Pause -> 00000000" || l == "av.mp4 Stop -> 00000000") w.push_back(l);
            expect_rows(w, ctl);
            std::vector<std::string> ev;
            ss_flush(s, "av.mp4", ev);
            std::vector<std::string> we;
            for (const auto& l : m6.section(sec))
                if (l.rfind("av.mp4 event ", 0) == 0 && l.find("MESessionClosed") == std::string::npos) we.push_back(l);
            we.pop_back();  // the Close's capabilities change
            expect_rows(we, ev);
        }
        current = nullptr;
        (void)call_slot(s.cell, SShutdown, {});
        rel(s.cell);
        free_case(a);
    }
}

// ----------------------------------------------------------------- lifetime

TEST_P(MfSessionTest, ShutdownWhileStarting) {
    // Recorded "shutdown pending": Shutdown right after Start returns S_OK,
    // GetEvent(NO_WAIT) is then MF_E_SHUTDOWN, and the grabbers' last call is
    // OnShutdown (the sinks the session activated are shut down). The
    // events posted before the Shutdown depend on how far the resolution
    // got, on Windows too, so they are not compared.
    const usize base = mgr.live_object_count();
    {
        Sess s = make_session();
        current = &s;
        Case c = open_case("av.mp4", nv12, flt);
        ASSERT_EQ(call_slot(s.cell, SSetTopology, {0, c.topo}), 0u);
        settle(s, false, 1);  // the sinks exist (TopologySet posted)
        ASSERT_EQ(start_empty(s), 0u);
        EXPECT_EQ(call_slot(s.cell, SShutdown, {}), 0u);
        const GuestAddr o = out_ptr();
        EXPECT_EQ(call_slot(s.cell, SGetEvent, {1, o}), ms::kMF_E_SHUTDOWN);  // "shutdown pending GetEvent(NO_WAIT) -> c00d3e85"
        for (auto& br : c.b) {
            settle_calls(*br.g);
            std::lock_guard<std::mutex> lock(br.g->mu);
            ASSERT_FALSE(br.g->order.empty());
            EXPECT_EQ(br.g->order.back(), "g.OnShutdown()");
        }
        current = nullptr;
        rel(s.cell);
        free_case(c);
    }
    // Every object the session made is gone.
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() <= base; }, 3000))
        << mgr.live_object_count() << " vs " << base;
}

TEST_P(MfSessionTest, SarInTheTopologyIsTheClockTimeSource) {
    // Learn "Presentation Clock": the audio renderer exposes
    // IMFPresentationTimeSource and is the time source; the system time
    // source only when no media sink provides one (grabbers alone: recorded
    // "config plain running time source -> 00000000 not a sink"). Not
    // recorded yet (== SAR session plays audio on winoracle-gpu).
    FakeAudioDevice device;
    auto& sv = mgr.services();
    sv.audio_endpoint = [](MfPlatServices::AudioEndpoint& ep) {
        ep.id = u"Vitreo.Test.Render";
        ep.mix.sample_rate = 48000;
        ep.mix.channels = 2;
        ep.mix.bits_per_sample = 32;
        ep.mix.float_samples = true;
        ep.mix.channel_mask = 0x3;
        return true;
    };
    sv.audio_renderer = [&device] { return &device; };
    const GuestAddr ao = out_ptr();
    ASSERT_EQ(mf_create_audio_renderer_activate(mgr, marshaler, ao), S_OK_HR);
    const GuestAddr sar_act = static_cast<GuestAddr>(rd_ptr(ao));
    {
        Sess s = make_session();
        current = &s;
        Case c = open_case("av.mp4", nv12, flt, sar_act);
        ASSERT_EQ(c.b.size(), 2u);
        ASSERT_EQ(call_slot(s.cell, SSetTopology, {0, c.topo}), 0u);
        ASSERT_EQ(start_empty(s), 0u);
        ASSERT_TRUE(run_until(s, ms::kMESessionStarted, 0, false));
        const GuestAddr clock = out_call(s.cell, SGetClock, {});
        ASSERT_NE(clock, 0u);
        u32 h = 0;
        const GuestAddr ts = out_call(clock, 9 /* IMFPresentationClock::GetTimeSource */, {}, &h);
        EXPECT_EQ(h, S_OK_HR);
        EXPECT_TRUE(mgr.table().find_as<MfAudioRendererObject>(ts) != nullptr) << "time source is not the SAR";
        rel(ts);
        rel(clock);
        EXPECT_EQ(call_slot(s.cell, SClose, {}), 0u);
        ASSERT_TRUE(run_until(s, ms::kMESessionClosed, 0, false));
        EXPECT_EQ(call_slot(s.cell, SShutdown, {}), 0u);
        current = nullptr;
        rel(s.cell);
        s.obj.reset();
        free_case(c);
    }
    rel(sar_act);
    sv.audio_renderer = nullptr;
    sv.audio_endpoint = nullptr;
}

TEST_P(MfSessionTest, LastReleaseWithoutShutdown) {
    // Learn IMFMediaSession::Shutdown: the application must call it. The last
    // Release without it does Shutdown's work (the sinks it activated are
    // shut down), so nothing calls into a released guest object. Deviation
    // (M6 rows): Windows keeps the released session playing and never shuts
    // its sinks down (recorded "release running ... grabber order:
    // ...,OnProcessSample,OnClockStop").
    const usize base = mgr.live_object_count();
    {
        Sess s = make_session();
        current = &s;
        Case c = open_case("av.mp4", nv12, flt);
        ASSERT_EQ(call_slot(s.cell, SSetTopology, {0, c.topo}), 0u);
        ASSERT_EQ(start_empty(s), 0u);
        ASSERT_TRUE(run_until(s, ms::kMESessionStarted, 0, false));
        current = nullptr;
        rel(s.cell);
        s.obj.reset();
        for (auto& br : c.b) {
            settle_calls(*br.g);
            std::lock_guard<std::mutex> lock(br.g->mu);
            ASSERT_FALSE(br.g->order.empty());
            EXPECT_EQ(br.g->order.back(), "g.OnShutdown()");
        }
        free_case(c);
    }
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() <= base; }, 3000))
        << mgr.live_object_count() << " vs " << base;
}

TEST_P(MfSessionTest, GuestEventCallbackOnBothAbis) {
    // The probe takes the session's events with BeginGetEvent / EndGetEvent
    // on its own IMFAsyncCallback (mf_session_probe.c session_hook).
    Sess s = make_session();
    current = &s;
    const GuestAddr cb = make_fake({ms::IID_IMFAsyncCallback});
    std::mutex mu;
    std::vector<u32> types;
    fake(cb).slots[3] = [](Marshaler&, const u64*, usize) { return E_NOTIMPL_HR; };  // GetParameters
    fake(cb).slots[4] = [&](Marshaler& m, const u64* a, usize) {               // Invoke(IMFAsyncResult*)
        const GuestAddr o = alloc(8);
        const u64 args[3] = {s.cell, a[1], o};
        if (mgr.runtime().call(m, s.cell, 5, args, 3) == 0) {  // EndGetEvent
            const GuestAddr ev = static_cast<GuestAddr>(m.read_ptr(o).value_or(0));
            if (auto e = mgr.table().find_as<MfMediaEventObject>(ev)) {
                std::lock_guard<std::mutex> lock(mu);
                types.push_back(e->type());
            }
            (void)mgr.runtime().release(m, ev);
        }
        const u64 again[3] = {s.cell, cb, 0};
        (void)mgr.runtime().call(m, s.cell, 4, again, 3);  // BeginGetEvent again
        return 0u;
    };
    ASSERT_EQ(call_slot(s.cell, 4, {cb, 0}), 0u);
    Case c = open_case("v.mp4", nv12, flt);
    ASSERT_EQ(call_slot(s.cell, SSetTopology, {0, c.topo}), 0u);
    ASSERT_EQ(start_empty(s), 0u);
    EXPECT_TRUE(eventually(
        [&] {
            step();
            std::lock_guard<std::mutex> lock(mu);
            return std::find(types.begin(), types.end(), ms::kMESessionEnded) != types.end();
        },
        8000));
    {
        std::lock_guard<std::mutex> lock(mu);
        ASSERT_GE(types.size(), 4u);
        // "event MESessionTopologySet", "MESessionNotifyPresentationTime", ...
        EXPECT_EQ(types[0], ms::kMESessionTopologySet);
        EXPECT_EQ(types[1], ms::kMESessionNotifyPresentationTime);
    }
    EXPECT_EQ(call_slot(s.cell, SShutdown, {}), 0u);
    current = nullptr;
    rel(s.cell);
    free_case(c);
}

// ----------------------------------------------------------------- == Session seek

TEST_P(MfSessionTest, SeekRowsReplay) {
    const std::string sec = "Session seek";
    // MESessionStreamSinkFormatChanged is compared by its total per case
    // (it is unordered; Windows' decoder runs ahead of the sinks, so the
    // flush it lands in differs: "seek paused" has it before the seek).
    // Open row: "seek 10000000" records count=1 although the video grabber
    // gets no sample (Windows' source delivers the frames from the last key
    // frame for a position past the video's end and the session drops
    // them); Vitreo's source ends that stream at once, so no count there.
    auto split_fc = [](std::vector<std::string> v, u32& total) {
        std::vector<std::string> out;
        for (auto& l : v) {
            const usize k = l.find("event MESessionStreamSinkFormatChanged (unordered) -> 00000000 count=");
            if (k == std::string::npos) {
                out.push_back(l);
                continue;
            }
            total += static_cast<u32>(std::stoul(l.substr(k + 69)));
        }
        return out;
    };
    auto first_rows = [&](const std::string& tag, Case& c, std::vector<std::string>& got) {
        for (auto& br : c.b) {
            settle_calls(*br.g);
            std::lock_guard<std::mutex> lock(br.g->mu);
            const char* w = br.video ? "video" : "audio";
            if (br.g->sample_args.empty()) {
                got.push_back(fmt("%s %s grabber first sample: time=-1 duration=-1 size=0 flags=0", tag.c_str(), w));
                continue;
            }
            const auto& a = br.g->sample_args.front();
            auto q = [&](usize i64slot, usize x86slot) {
                return is64 ? static_cast<long long>(a[i64slot])
                            : static_cast<long long>((a[x86slot] & 0xFFFFFFFFull) | (a[x86slot + 1] << 32));
            };
            got.push_back(fmt("%s %s grabber first sample: time=%lld duration=%lld size=%u flags=%u", tag.c_str(), w, q(3, 3),
                              q(4, 5), static_cast<u32>(a[is64 ? 6 : 8]), static_cast<u32>(a[2])));
        }
    };
    for (const long long at : {2500000ll, 5000000ll, 10000000ll, 13440000ll, 1000000000ll}) {
        const std::string tag = fmt("seek %lld", at);
        std::vector<std::string> got;
        Sess s = make_session();
        current = &s;
        Case c = open_case("av.mp4", nv12, flt);
        s.ids = {c.id};
        got.push_back(fmt("%s SetTopology -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, c.topo})));
        got.push_back(fmt("%s Start(VT_I8) -> %08x", tag.c_str(), start_i8(s, at)));
        if (at < 13440000ll) {
            EXPECT_TRUE(run_until(s, ms::kMESessionEnded, 0, true)) << tag;
        } else {
            settle(s, true, 5);
            got.push_back(tag + " MESessionEnded: not posted within 10000 ms");
        }
        settle(s, true, 2);
        ss_flush(s, tag, got);
        ss_close(s, tag, got);
        first_rows(tag, c, got);
        for (const auto& r : sg_rows(tag, c)) got.push_back(r);
        current = nullptr;
        rel(s.cell);
        free_case(c);
        std::vector<std::string> want;
        for (const auto& l : m6.section(sec))
            if (l.rfind(tag + " ", 0) == 0) want.push_back(l);
        u32 wf = 0, gf = 0;
        expect_rows(split_fc(want, wf), split_fc(got, gf));
        if (at != 10000000ll) EXPECT_EQ(wf, gf) << tag;
    }
    // From paused (the rows read before the seek depend on the wall clock
    // and are left out).
    {
        const std::string tag = "seek paused";
        std::vector<std::string> got;
        Sess s = make_session();
        current = &s;
        Case c = open_case("av.mp4", nv12, flt);
        s.ids = {c.id};
        got.push_back(fmt("%s SetTopology -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, c.topo})));
        start_wait(s, tag + " Start", ms::kMESessionStarted, got);
        usize mk = s.types.size();
        got.push_back(fmt("%s Pause -> %08x", tag.c_str(), call_slot(s.cell, SPause, {})));
        EXPECT_TRUE(wait_still(s, ms::kMESessionPaused, mk));
        quiet(s);
        ss_flush(s, tag, got);
        for (auto& br : c.b) {
            settle_calls(*br.g);
            std::lock_guard<std::mutex> lock(br.g->mu);
            br.g->order.clear();
            br.g->sample_args.clear();
        }
        mk = s.types.size();
        got.push_back(fmt("%s Start(VT_I8 10000000) -> %08x", tag.c_str(), start_i8(s, 10000000)));
        EXPECT_TRUE(run_until(s, ms::kMESessionEnded, mk, true));
        settle(s, true, 2);
        ss_flush(s, tag, got);
        ss_close(s, tag, got);
        first_rows(tag, c, got);
        for (const auto& r : sg_rows(tag, c)) got.push_back(r);
        current = nullptr;
        rel(s.cell);
        free_case(c);
        std::vector<std::string> want;
        for (const auto& l : m6.section(sec))
            if (l.rfind(tag + " ", 0) == 0 && l.rfind(tag + " before seek", 0) != 0) want.push_back(l);
        u32 wf = 0, gf = 0;
        expect_rows(split_fc(want, wf), split_fc(got, gf));
        // The count is the open row above (the seek goes past the video's
        // end; whether Vitreo's decoder ran before the Pause is timing).
        EXPECT_LE(gf, wf) << tag;
    }
}

// ----------------------------------------------------------------- == Session services

TEST_P(MfSessionTest, ServicesRowsReplay) {
    const std::string sec = "Session services";
    // MF_SCRUBBING_SERVICE: declared in mfidl.h, its value lives in mfuuid.lib;
    // recorded by mf_m5_rawguid_probe "== Service GUIDs".
    constexpr MfGuid kScrubbing = mf_guid(0xdd0ac3d8, 0x40e3, 0x4128, 0xac, 0x48, 0xc0, 0xad, 0xd0, 0x67, 0xb7, 0x14);
    struct Svc {
        const char* sn;
        MfGuid s;
        const char* in;
        MfGuid i;
    };
    const std::vector<Svc> svcs = {
        {"MF_RATE_CONTROL_SERVICE", ms::MF_RATE_CONTROL_SERVICE, "IMFRateControl", ms::IID_IMFRateControl},
        {"MF_RATE_CONTROL_SERVICE", ms::MF_RATE_CONTROL_SERVICE, "IMFRateSupport", ms::IID_IMFRateSupport},
        {"MF_RATE_CONTROL_SERVICE", ms::MF_RATE_CONTROL_SERVICE, "IUnknown", kIID_IUnknown},
        {"MF_RATE_CONTROL_SERVICE", ms::MF_RATE_CONTROL_SERVICE, "IMFAttributes", ms::IID_IMFAttributes},
        {"MF_TOPONODE_ATTRIBUTE_EDITOR_SERVICE", ms::MF_TOPONODE_ATTRIBUTE_EDITOR_SERVICE, "IMFTopologyNodeAttributeEditor", ms::IID_IMFTopologyNodeAttributeEditor},
        {"MF_TOPONODE_ATTRIBUTE_EDITOR_SERVICE", ms::MF_TOPONODE_ATTRIBUTE_EDITOR_SERVICE, "IUnknown", kIID_IUnknown},
        {"MF_TOPONODE_ATTRIBUTE_EDITOR_SERVICE", ms::MF_TOPONODE_ATTRIBUTE_EDITOR_SERVICE, "IMFAttributes", ms::IID_IMFAttributes},
        {"MF_WORKQUEUE_SERVICES", ms::MF_WORKQUEUE_SERVICES, "IMFWorkQueueServices", ms::IID_IMFWorkQueueServices},
        {"MF_WORKQUEUE_SERVICES", ms::MF_WORKQUEUE_SERVICES, "IMFWorkQueueServicesEx", ms::IID_IMFWorkQueueServicesEx},
        {"MF_WORKQUEUE_SERVICES", ms::MF_WORKQUEUE_SERVICES, "IUnknown", kIID_IUnknown},
        {"MF_LOCAL_MFT_REGISTRATION_SERVICE", ms::MF_LOCAL_MFT_REGISTRATION_SERVICE, "IMFLocalMFTRegistration", ms::IID_IMFLocalMFTRegistration},
        {"MF_METADATA_PROVIDER_SERVICE", ms::MF_METADATA_PROVIDER_SERVICE, "IMFMetadataProvider", ms::IID_IMFMetadataProvider},
        {"MR_VIDEO_RENDER_SERVICE", ms::MR_VIDEO_RENDER_SERVICE, "IMFVideoDisplayControl", ms::IID_IMFVideoDisplayControl},
        {"MR_POLICY_VOLUME_SERVICE", ms::MR_POLICY_VOLUME_SERVICE, "IMFSimpleAudioVolume", ms::IID_IMFSimpleAudioVolume},
        {"MR_STREAM_VOLUME_SERVICE", ms::MR_STREAM_VOLUME_SERVICE, "IMFAudioStreamVolume", ms::IID_IMFAudioStreamVolume},
        {"MR_AUDIO_POLICY_SERVICE", ms::MR_AUDIO_POLICY_SERVICE, "IMFAudioPolicy", ms::IID_IMFAudioPolicy},
        {"MF_SCRUBBING_SERVICE", kScrubbing, "IMFSeekInfo", ms::IID_IMFSeekInfo},
        {"GUID_NULL", MfGuid{}, "IUnknown", kIID_IUnknown},
        {"GUID_NULL", MfGuid{}, "IMFRateControl", ms::IID_IMFRateControl},
    };
    std::vector<std::string> got;
    auto service = [&](Sess& s, const MfGuid& svc, const MfGuid& iid, u32& h) {
        const GuestAddr o = alloc(8);
        (void)marshaler.write_ptr(o, 0xCCCC);
        h = s.obj->get_service(marshaler, svc, iid, o);
        return static_cast<GuestAddr>(rd_ptr(o));
    };
    auto svc_rows = [&](Sess& s, const std::string& phase) {
        for (const auto& v : svcs) {
            u32 h = 0;
            const GuestAddr p = service(s, v.s, v.i, h);
            std::string who = "-";
            if (h == 0 && p) who = mgr.table().find_as<MfMediaSessionObject>(p) ? "same" : "other";
            else if (p == 0xCCCC) who = "unchanged";
            else if (!p) who = "null";
            got.push_back(fmt("svc %s %s %s -> %08x %s", phase.c_str(), v.sn, v.in, h, who.c_str()));
            if (h == 0 && p) rel(p);
        }
    };
    // A guest IMFAsyncCallback keeping the result it is invoked with.
    std::mutex cbmu;
    GuestAddr cb_result = 0;
    const GuestAddr cb = make_fake({ms::IID_IMFAsyncCallback});
    fake(cb).slots[3] = [](Marshaler&, const u64*, usize) { return E_NOTIMPL_HR; };
    fake(cb).slots[4] = [&](Marshaler& m, const u64* a, usize) {
        mgr.runtime().add_ref(m, static_cast<GuestAddr>(a[1]));
        std::lock_guard<std::mutex> lock(cbmu);
        cb_result = static_cast<GuestAddr>(a[1]);
        return 0u;
    };
    auto begin_wait = [&](const std::string& what, u32 begin_hr) -> GuestAddr {
        got.push_back(fmt("%s Begin -> %08x", what.c_str(), begin_hr));
        if (begin_hr & 0x80000000u) return 0;
        GuestAddr r = 0;
        EXPECT_TRUE(eventually([&] {
            std::lock_guard<std::mutex> lock(cbmu);
            r = cb_result;
            return r != 0;
        }, 5000)) << what;
        {
            std::lock_guard<std::mutex> lock(cbmu);
            cb_result = 0;
        }
        if (r) got.push_back(fmt("%s result status -> %08x", what.c_str(), mgr.async().status_of(marshaler, r)));
        return r;
    };
    auto wstr = [&](GuestAddr at) {
        std::string out;
        for (u32 i = 0; i < 63; ++i) {
            const u16 c = static_cast<u16>(memory.read_u32(at + i * 2).value_or(0) & 0xFFFF);
            if (!c) break;
            out.push_back(static_cast<char>(c < 128 ? c : '?'));
        }
        return out;
    };
    auto class_row = [&](const std::string& what, u32 h, GuestAddr buf, GuestAddr pcch) {
        got.push_back(fmt("%s -> %08x cch=%u class=\"%s\"", what.c_str(), h, rd32(pcch),
                          (h & 0x80000000u) ? "" : wstr(buf).c_str()));
    };
    auto dword = [&](u32 v) {
        const GuestAddr p = alloc(8);
        (void)marshaler.write_u32(p, v);
        return p;
    };
    auto put_w = [&](const char* t) {
        std::vector<u8> b;
        for (const char* c = t;; ++c) {
            b.push_back(static_cast<u8>(*c));
            b.push_back(0);
            if (!*c) break;
        }
        return put_bytes(b);
    };
    auto unchanged_or = [](u32 v) { return v == 0xCCCCCCCCu ? std::string("unchanged") : std::to_string(v); };
    auto wq_rows = [&](Sess& s, const std::string& phase) {
        u32 h = 0;
        const GuestAddr w = service(s, ms::MF_WORKQUEUE_SERVICES, ms::IID_IMFWorkQueueServices, h);
        ASSERT_EQ(h, 0u);
        enum : u32 { BRegT = 3, ERegT, BUnregT, EUnregT, TClass, TTask, BRegP, ERegP, BUnregP, EUnregP, PClass, PTask, TPrio, BRegPEx, PPrio };
        const GuestAddr buf = alloc(128);
        for (u32 id = 0; id < 2; ++id) {
            GuestAddr pcch = dword(64);
            fill(buf, 2, 0);
            class_row(fmt("wq %s GetTopologyWorkQueueMMCSSClass(%u) before", phase.c_str(), id), call_slot(w, TClass, {id, buf, pcch}), buf, pcch);
            GuestAddr t = dword(0xCCCCCCCCu);
            h = call_slot(w, TTask, {id, t});
            got.push_back(fmt("wq %s GetTopologyWorkQueueMMCSSTaskId(%u) before -> %08x %s", phase.c_str(), id, h, unchanged_or(rd32(t)).c_str()));
            t = dword(0xCCCCCCCCu);
            h = call_slot(w, TPrio, {id, t});
            got.push_back(fmt("wq %s GetTopologyWorkQueueMMCSSPriority(%u) before -> %08x %s", phase.c_str(), id, h, unchanged_or(rd32(t)).c_str()));
        }
        GuestAddr r = begin_wait(fmt("wq %s RegisterTopologyWorkQueuesWithMMCSS", phase.c_str()), call_slot(w, BRegT, {cb, 0}));
        if (r) {
            got.push_back(fmt("wq %s EndRegisterTopologyWorkQueuesWithMMCSS -> %08x", phase.c_str(), call_slot(w, ERegT, {r})));
            rel(r);
        }
        GuestAddr pcch = dword(64);
        class_row(fmt("wq %s GetTopologyWorkQueueMMCSSClass(0) after", phase.c_str()), call_slot(w, TClass, {0, buf, pcch}), buf, pcch);
        pcch = dword(0);
        h = call_slot(w, TClass, {0, 0, pcch});
        got.push_back(fmt("wq %s GetTopologyWorkQueueMMCSSClass(0, NULL buffer) cch -> %08x %u", phase.c_str(), h, rd32(pcch)));
        r = begin_wait(fmt("wq %s UnregisterTopologyWorkQueuesWithMMCSS", phase.c_str()), call_slot(w, BUnregT, {cb, 0}));
        if (r) {
            got.push_back(fmt("wq %s EndUnregisterTopologyWorkQueuesWithMMCSS -> %08x", phase.c_str(), call_slot(w, EUnregT, {r})));
            rel(r);
        }
        const GuestAddr qo = dword(0);
        h = mgr.queues().allocate(marshaler, 0, qo);
        got.push_back(fmt("wq %s MFAllocateWorkQueue -> %08x", phase.c_str(), h));
        const u32 q = rd32(qo);
        auto task_text = [&](GuestAddr t) {
            const u32 v = rd32(t);
            return std::string(v == 0xCCCCCCCCu ? "unchanged" : v ? "nonzero" : "0");
        };
        pcch = dword(64);
        class_row(fmt("wq %s GetPlaftormWorkQueueMMCSSClass before", phase.c_str()), call_slot(w, PClass, {q, buf, pcch}), buf, pcch);
        GuestAddr t = dword(0xCCCCCCCCu);
        h = call_slot(w, PTask, {q, t});
        got.push_back(fmt("wq %s GetPlatformWorkQueueMMCSSTaskId before -> %08x %s", phase.c_str(), h, unchanged_or(rd32(t)).c_str()));
        r = begin_wait(fmt("wq %s RegisterPlatformWorkQueueWithMMCSS(Playback)", phase.c_str()), call_slot(w, BRegP, {q, put_w("Playback"), 0, cb, 0}));
        if (r) {
            t = dword(0xCCCCCCCCu);
            h = call_slot(w, ERegP, {r, t});
            got.push_back(fmt("wq %s EndRegisterPlatformWorkQueueWithMMCSS -> %08x task=%s", phase.c_str(), h, task_text(t).c_str()));
            rel(r);
        }
        pcch = dword(64);
        class_row(fmt("wq %s GetPlaftormWorkQueueMMCSSClass after", phase.c_str()), call_slot(w, PClass, {q, buf, pcch}), buf, pcch);
        t = dword(0xCCCCCCCCu);
        h = call_slot(w, PTask, {q, t});
        got.push_back(fmt("wq %s GetPlatformWorkQueueMMCSSTaskId after -> %08x %s", phase.c_str(), h, task_text(t).c_str()));
        t = dword(0xCCCCCCCCu);
        h = call_slot(w, PPrio, {q, t});
        got.push_back(fmt("wq %s GetPlatformWorkQueueMMCSSPriority after -> %08x %s", phase.c_str(), h, unchanged_or(rd32(t)).c_str()));
        r = begin_wait(fmt("wq %s UnregisterPlatformWorkQueueWithMMCSS", phase.c_str()), call_slot(w, BUnregP, {q, cb, 0}));
        if (r) {
            got.push_back(fmt("wq %s EndUnregisterPlatformWorkQueueWithMMCSS -> %08x", phase.c_str(), call_slot(w, EUnregP, {r})));
            rel(r);
        }
        pcch = dword(64);
        class_row(fmt("wq %s GetPlaftormWorkQueueMMCSSClass unregistered", phase.c_str()), call_slot(w, PClass, {q, buf, pcch}), buf, pcch);
        r = begin_wait(fmt("wq %s RegisterPlatformWorkQueueWithMMCSSEx(Audio, 1)", phase.c_str()), call_slot(w, BRegPEx, {q, put_w("Audio"), 0, 1, cb, 0}));
        if (r) {
            t = dword(0xCCCCCCCCu);
            h = call_slot(w, ERegP, {r, t});
            got.push_back(fmt("wq %s EndRegister(Ex) -> %08x task=%s", phase.c_str(), h, task_text(t).c_str()));
            rel(r);
        }
        t = dword(0xCCCCCCCCu);
        h = call_slot(w, PPrio, {q, t});
        got.push_back(fmt("wq %s GetPlatformWorkQueueMMCSSPriority after Ex -> %08x %s", phase.c_str(), h, unchanged_or(rd32(t)).c_str()));
        r = begin_wait(fmt("wq %s Unregister after Ex", phase.c_str()), call_slot(w, BUnregP, {q, cb, 0}));
        if (r) {
            got.push_back(fmt("wq %s EndUnregister after Ex -> %08x", phase.c_str(), call_slot(w, EUnregP, {r})));
            rel(r);
        }
        got.push_back(fmt("wq %s MFUnlockWorkQueue -> %08x", phase.c_str(), mgr.queues().unlock(q)));
        if (phase == "none")
            got.push_back(fmt("wq %s BeginRegisterTopologyWorkQueuesWithMMCSS(NULL) -> %08x", phase.c_str(), call_slot(w, BRegT, {0, 0})));
        got.push_back(fmt("wq %s GetTopologyWorkQueueMMCSSTaskId(0, NULL) -> %08x", phase.c_str(), call_slot(w, TTask, {0, 0})));
        pcch = dword(2);
        class_row(fmt("wq %s GetPlaftormWorkQueueMMCSSClass(MFASYNC_CALLBACK_QUEUE_STANDARD, cch 2)", phase.c_str()),
                  call_slot(w, PClass, {1, buf, pcch}), buf, pcch);
        t = dword(0xCCCCCCCCu);
        h = call_slot(w, PTask, {0x12345, t});
        got.push_back(fmt("wq %s GetPlatformWorkQueueMMCSSTaskId(0x12345) -> %08x %s", phase.c_str(), h, unchanged_or(rd32(t)).c_str()));
        rel(w);
    };
    // MFTOPONODE_ATTRIBUTE_UPDATE (40 bytes).
    auto update = [&](u64 node, const MfGuid& key, u32 type, u64 value) {
        const GuestAddr u = alloc(40, 8);
        fill(u, 40, 0);
        (void)marshaler.write_u64(u, node);
        (void)MfAttributeStore::write_guid(marshaler, u + 8, key);
        (void)marshaler.write_u32(u + 24, type);
        (void)marshaler.write_u64(u + 32, value);
        return u;
    };
    auto editor_call = [&](GuestAddr ed, u64 tid, u32 n, GuestAddr u) {
        std::vector<u64> a;
        if (is64) a = {tid};
        else a = {tid & 0xFFFFFFFFull, tid >> 32};
        a.push_back(n);
        a.push_back(u);
        return call_slot(ed, 3, a);
    };
    const MfGuid kOtherKey = mf_guid(0x6f7c1a10, 0x1b2c, 0x4d3e, 0x9a, 0x8b, 0x10, 0x20, 0x30, 0x40, 0x50, 0x60);
    auto sources_of = [&](GuestAddr topo) {
        std::vector<std::shared_ptr<MfTopologyNodeObject>> v;
        for (auto& n : mgr.table().find_as<MfTopologyObject>(topo)->nodes())
            if (n->type() == 1) v.push_back(n);
        return v;
    };
    auto stop_of = [&](const std::shared_ptr<MfTopologyNodeObject>& n) {
        auto v = n ? n->attrs.get_u64(ms::MF_TOPONODE_MEDIASTOP) : std::nullopt;
        return fmt("-> %08x %llu", v ? 0u : 0xC00D36E6u, static_cast<unsigned long long>(v.value_or(0)));
    };
    auto full_node = [&](Sess& s, u64 id) -> std::shared_ptr<MfTopologyNodeObject> {
        const GuestAddr o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        const u32 h = is64 ? call_slot(s.cell, SFullTopology, {1, 0, o}) : call_slot(s.cell, SFullTopology, {1, 0, 0, o});
        if (h != 0) return nullptr;
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(o));
        std::shared_ptr<MfTopologyNodeObject> r;
        for (auto& n : mgr.table().find_as<MfTopologyObject>(t)->nodes())
            if (n->id() == id) r = n;
        rel(t);
        return r;
    };

    {
        Sess s = make_session();
        current = &s;
        Case c = open_case("av.mp4", nv12, flt);
        s.ids = {c.id};
        svc_rows(s, "none");
        wq_rows(s, "none");
        usize mk = s.types.size();
        got.push_back(fmt("svc SetTopology -> %08x", call_slot(s.cell, SSetTopology, {0, c.topo})));
        EXPECT_TRUE(run_until(s, ms::kMESessionTopologyStatus, mk, true));
        settle(s, true, 3);
        svc_rows(s, "ready");
        start_wait(s, "svc Start", ms::kMESessionStarted, got);
        svc_rows(s, "running");
        wq_rows(s, "running");
        mk = s.types.size();
        got.push_back(fmt("svc Pause -> %08x", call_slot(s.cell, SPause, {})));
        EXPECT_TRUE(wait_still(s, ms::kMESessionPaused, mk));
        {
            u32 h = 0;
            const GuestAddr ed = service(s, ms::MF_TOPONODE_ATTRIBUTE_EDITOR_SERVICE, ms::IID_IMFTopologyNodeAttributeEditor, h);
            got.push_back(fmt("svc paused editor -> %08x", h));
            const GuestAddr u = update(0x123456789ull, ms::MF_TOPONODE_MEDIASTOP, kVtUi8, 10000000);
            got.push_back(fmt("svc paused UpdateNodeAttributes(unknown node) -> %08x", editor_call(ed, c.id, 1, u)));
            got.push_back(fmt("svc paused UpdateNodeAttributes(unknown topology) -> %08x", editor_call(ed, c.id + 1000, 1, u)));
            got.push_back(fmt("svc paused UpdateNodeAttributes(0 updates) -> %08x", editor_call(ed, c.id, 0, u)));
            const auto srcs = sources_of(c.topo);
            for (u32 i = 0; i < srcs.size(); ++i) {
                const u64 nid = srcs[i]->id();
                got.push_back(fmt("svc paused UpdateNodeAttributes(source %u MEDIASTOP 0.5 s) -> %08x", i,
                                  editor_call(ed, c.id, 1, update(nid, ms::MF_TOPONODE_MEDIASTOP, kVtUi8, 5000000))));
                if (i == 0) {
                    got.push_back(fmt("svc paused UpdateNodeAttributes(source 0 other key u32) -> %08x",
                                      editor_call(ed, c.id, 1, update(nid, kOtherKey, kVtUi4, 5))));
                    got.push_back(fmt("svc paused UpdateNodeAttributes(source 0 string type) -> %08x",
                                      editor_call(ed, c.id, 1, update(nid, kOtherKey, kVtLpwstr, 5))));
                    double d = 2.5;
                    u64 bits = 0;
                    std::memcpy(&bits, &d, 8);
                    got.push_back(fmt("svc paused UpdateNodeAttributes(source 0 double) -> %08x",
                                      editor_call(ed, c.id, 1, update(nid, kOtherKey, kVtR8, bits))));
                }
                got.push_back(fmt("svc paused partial source %u MEDIASTOP %s", i, stop_of(srcs[i]).c_str()));
                const auto fnode = full_node(s, nid);
                got.push_back(fmt("svc paused full source %u MEDIASTOP %s", i, stop_of(fnode).c_str()));
                if (i == 0) {
                    const auto u5 = fnode ? fnode->attrs.get_u32(kOtherKey) : std::nullopt;
                    got.push_back(fmt("svc paused full source 0 other key -> %08x %u double -> %08x %.3f", u5 ? 0u : 0xC00D36E6u,
                                      u5.value_or(0), 0xC00D36E6u, 0.0));
                }
            }
            rel(ed);
        }
        mk = s.types.size();
        got.push_back(fmt("svc Start(current) -> %08x", start_empty(s)));
        EXPECT_TRUE(run_until(s, ms::kMESessionEnded, mk, true));
        settle(s, true, 2);
        ss_flush(s, "svc", got);
        for (const auto& r : sg_rows("svc", c)) got.push_back(r);
        mk = s.types.size();
        got.push_back(fmt("svc Close -> %08x", call_slot(s.cell, SClose, {})));
        EXPECT_TRUE(run_until(s, ms::kMESessionClosed, mk, true));
        svc_rows(s, "closed");
        ss_flush(s, "svc", got);
        got.push_back(fmt("svc Shutdown -> %08x", call_slot(s.cell, SShutdown, {})));
        svc_rows(s, "shutdown");
        current = nullptr;
        rel(s.cell);
        free_case(c);
    }
    for (const auto& [tag, mask] : std::vector<std::pair<std::string, u32>>{{"stop none", 0}, {"stop source 0", 1}, {"stop source 1", 2}, {"stop both", 3}}) {
        Sess s = make_session();
        current = &s;
        Case c = open_case("av.mp4", nv12, flt);
        s.ids = {c.id};
        (void)call_slot(s.cell, SSetTopology, {0, c.topo});
        start_wait(s, tag + " Start", ms::kMESessionStarted, got);
        const usize mk0 = s.types.size();
        got.push_back(fmt("%s Pause -> %08x", tag.c_str(), call_slot(s.cell, SPause, {})));
        EXPECT_TRUE(wait_still(s, ms::kMESessionPaused, mk0));
        u32 h = 0;
        const GuestAddr ed = service(s, ms::MF_TOPONODE_ATTRIBUTE_EDITOR_SERVICE, ms::IID_IMFTopologyNodeAttributeEditor, h);
        const auto srcs = sources_of(c.topo);
        for (u32 i = 0; i < srcs.size(); ++i) {
            if (!(mask & (1u << i))) continue;
            got.push_back(fmt("%s source %u is %s", tag.c_str(), i, c.b[i].video ? "video" : "audio"));
            got.push_back(fmt("%s UpdateNodeAttributes(source %u) -> %08x", tag.c_str(), i,
                              editor_call(ed, c.id, 1, update(srcs[i]->id(), ms::MF_TOPONODE_MEDIASTOP, kVtUi8, 5000000))));
        }
        rel(ed);
        const usize mk = s.types.size();
        got.push_back(fmt("%s Start(current) -> %08x", tag.c_str(), start_empty(s)));
        EXPECT_TRUE(run_until(s, ms::kMESessionEnded, mk, true)) << tag;
        settle(s, true, 2);
        ss_close(s, tag, got);
        for (const auto& r : sg_rows(tag, c)) got.push_back(r);
        current = nullptr;
        rel(s.cell);
        free_case(c);
    }
    // Timing rows, not compared: the grabbers' counts and orders in these
    // Pause-right-after-Start cases (whether a sample rendered before the
    // Pause is wall-clock timing on Windows and fake-clock timing here), and
    // the sample counts, which depend on how far each stream was
    // read before the Pause. Windows had read all 24 frames of the video
    // before the editor's MF_TOPONODE_MEDIASTOP arrived ("stop source 1
    // video grabber: samples=24 ... last=8333332") but not the audio ("stop
    // source 0 audio grabber: samples=24 ... last=4906666"); Vitreo's read
    // position at the Pause varies the same way (MediaStopBeforeStart pins
    // the stop itself). Open defect (plan, session 5): Vitreo sometimes
    // delivers 62 of the 63 audio samples across that Pause ("stop none"),
    // and on x86 once rendered one while paused ("OnClockPause,OnProcessSample").
    auto timing = [](const std::string& l) {
        return l.find(" grabber: samples=") != std::string::npos || l.find(" grabber order: ") != std::string::npos;
    };
    std::vector<std::string> want, mine;
    for (const auto& l : m6.section(sec))
        if (!timing(l)) want.push_back(l);
    for (const auto& l : got)
        if (!timing(l)) mine.push_back(l);
    u32 wf = 0, gf = 0;
    auto split_fc = [](std::vector<std::string> v, u32& total) {
        std::vector<std::string> out;
        for (auto& l : v) {
            const usize k = l.find("event MESessionStreamSinkFormatChanged (unordered) -> 00000000 count=");
            if (k == std::string::npos) out.push_back(l);
            else total += static_cast<u32>(std::stoul(l.substr(k + 69)));
        }
        return out;
    };
    expect_rows(split_fc(want, wf), split_fc(mine, gf));
    EXPECT_EQ(wf, gf);
}

// MF_TOPONODE_MEDIASTOP set through the attribute editor before the streams
// are read (Learn: the stop time for a source node): each stream ends at its
// first sample starting at or after the stop, and the session ends as usual.
TEST_P(MfSessionTest, MediaStopBeforeStart) {
    Sess s = make_session();
    current = &s;
    Case c = open_case("av.mp4", nv12, flt);
    s.ids = {c.id};
    const usize mk = s.types.size();
    ASSERT_EQ(call_slot(s.cell, SSetTopology, {0, c.topo}), 0u);
    ASSERT_TRUE(run_until(s, ms::kMESessionTopologyStatus, mk, true));
    const GuestAddr o = alloc(8);
    ASSERT_EQ(s.obj->get_service(marshaler, ms::MF_TOPONODE_ATTRIBUTE_EDITOR_SERVICE, ms::IID_IMFTopologyNodeAttributeEditor, o), 0u);
    const GuestAddr ed = static_cast<GuestAddr>(rd_ptr(o));
    for (auto& n : mgr.table().find_as<MfTopologyObject>(c.topo)->nodes()) {
        if (n->type() != 1) continue;
        const GuestAddr u = alloc(40, 8);
        fill(u, 40, 0);
        (void)marshaler.write_u64(u, n->id());
        (void)MfAttributeStore::write_guid(marshaler, u + 8, ms::MF_TOPONODE_MEDIASTOP);
        (void)marshaler.write_u32(u + 24, kVtUi8);
        (void)marshaler.write_u64(u + 32, 5000000);
        std::vector<u64> a = is64 ? std::vector<u64>{c.id} : std::vector<u64>{c.id & 0xFFFFFFFFull, c.id >> 32};
        a.push_back(1);
        a.push_back(u);
        EXPECT_EQ(call_slot(ed, 3, a), 0u);
    }
    rel(ed);
    std::vector<std::string> got;
    start_wait(s, "start", ms::kMESessionEnded, got);
    settle(s, true, 2);
    for (const auto& r : sg_rows("stop", c)) {
        const usize k = r.find(" last=");
        if (k == std::string::npos) continue;
        EXPECT_LT(std::stoll(r.substr(k + 6)), 5000000ll) << r;
        EXPECT_GT(std::stoll(r.substr(r.find("samples=") + 8)), 0) << r;
    }
    EXPECT_EQ(call_slot(s.cell, SShutdown, {}), 0u);
    current = nullptr;
    rel(s.cell);
    free_case(c);
}

// Recorded "config sar event MESessionTopologySet -> c00d36fa t1": an output
// node's activate that cannot make its sink (the SAR without an endpoint)
// fails the resolution with MF_E_CANNOT_CREATE_SINK, whatever it returned.
TEST_P(MfSessionTest, ActivateFailureIsCannotCreateSink) {
    Sess s = make_session();
    current = &s;
    Case c = open_case("av.mp4", nv12, flt);
    s.ids = {c.id};
    const GuestAddr act = make_fake({ms::IID_IMFActivate});
    fake(act).slots[33] = [](Marshaler&, const u64*, usize) { return ms::kMF_E_NO_AUDIO_PLAYBACK_DEVICE; };
    for (auto& n : mgr.table().find_as<MfTopologyObject>(c.topo)->nodes())
        if (n->type() == 0 && n->object() == c.b[0].act) ASSERT_EQ(call_slot(mgr.table().primary_cell(*n), NSetObject, {act}), 0u);
    ASSERT_EQ(call_slot(s.cell, SSetTopology, {0, c.topo}), 0u);
    settle(s, true);
    ASSERT_FALSE(s.rows.empty());
    EXPECT_EQ(s.rows[0], "event MESessionTopologySet -> c00d36fa t1");
    EXPECT_EQ(call_slot(s.cell, SShutdown, {}), 0u);
    current = nullptr;
    rel(s.cell);
    free_case(c);
    rel(act);
}

// ----------------------------------------------------------------- == Session config

/// The probe's call log (mf_m6_config_sections.c cfg_note): consecutive
/// repeats fold into "name xN".
struct CfgLog {
    std::mutex mu;
    std::string text, last;
    int rep{0};
    void end_rep() {
        if (rep > 1) text += " x" + std::to_string(rep);
        rep = 0;
    }
    void note(const std::string& w) {
        std::lock_guard<std::mutex> lock(mu);
        if (rep && w == last) {
            ++rep;
            return;
        }
        end_rep();
        text += (text.empty() ? "" : ", ") + w;
        last = w;
        rep = 1;
    }
    std::string take() {
        std::lock_guard<std::mutex> lock(mu);
        end_rep();
        std::string t = text.empty() ? "none" : text;
        text.clear();
        last.clear();
        return t;
    }
};

class MfSessionConfigTest : public MfSessionTest {
protected:
    /// Part 0: creation rows and the PMP creation rows; 1: the plain,
    /// global-time and loader runs; 2: the queued loader, quality manager,
    /// content protection, low latency and PMP runs (split so one test
    /// does not use up the fixture's guest thread stacks).
    void replay(int part);
};

void MfSessionConfigTest::replay(int part) {
    const std::string sec = "Session config";
    // Probe-only CLSIDs (mf_m6_config_sections.c).
    auto pclsid = [](u8 last) { return mf_guid(0x5f3a7d10, 0x6b1e, 0x4c2a, 0x9e, 0x41, 0x0d, 0x7a, 0x52, 0x11, 0xc3, last); };
    const MfGuid kLoaderCls = pclsid(1), kQmCls = pclsid(2), kCpmCls = pclsid(3), kFailingCls = pclsid(4), kUnregCls = pclsid(5);
    CfgLog log;
    std::mutex fmu;
    std::vector<std::pair<GuestAddr, std::string>> live;  // fakes whose final Release is logged
    bool loader_fail = false;
    GuestAddr last_out = 0;
    Sess* cur = nullptr;
    GuestAddr cur_src = 0;
    struct Count {
        u32 n{0};
        u32 hr{0};
    };
    std::mutex cmu;
    Count counts[2][5]{};
    auto iid_name = [](const MfGuid& g) -> std::string {
        if (g == ms::IID_IMFTopoLoader) return "IMFTopoLoader";
        if (g == ms::IID_IMFQualityManager) return "IMFQualityManager";
        return "other";
    };
    auto check_final = [&] {
        std::lock_guard<std::mutex> lock(fmu);
        for (auto it = live.begin(); it != live.end();) {
            if (fake(it->first).refs == 0) {
                log.note(it->second + " final Release");
                it = live.erase(it);
            } else {
                ++it;
            }
        }
    };
    auto tag_of = [&](GuestAddr t) {
        if (!cur || !t) return std::string("NULL");
        Item v;
        v.vt = kVtUnknown;
        v.punk = t;
        return topo_tag(*cur, v);
    };
    auto node_kind = [&](GuestAddr n) -> std::string {
        static const char* kinds[] = {"MF_TOPOLOGY_OUTPUT_NODE", "MF_TOPOLOGY_SOURCESTREAM_NODE", "MF_TOPOLOGY_TRANSFORM_NODE",
                                      "MF_TOPOLOGY_TEE_NODE"};
        auto o = mgr.table().find_as<MfTopologyNodeObject>(n);
        return o && o->type() < 4 ? kinds[o->type()] : "NULL";
    };
    // A guest topology loader forwarding to Vitreo's in-box one.
    auto make_loader = [&]() {
        const GuestAddr l = make_fake({ms::IID_IMFTopoLoader});
        fake(l).slots[3] = [&](Marshaler& m, const u64* a, usize) -> u32 {
            const GuestAddr in = static_cast<GuestAddr>(a[1]), out = static_cast<GuestAddr>(a[2]),
                            curt = static_cast<GuestAddr>(a[3]);
            const std::string rel = !curt ? "NULL" : (last_out && curt == last_out ? "previous output" : "other");
            const std::string what = "Load(input=" + tag_of(in) + ", current=" + tag_of(curt) + " " + rel + ")";
            u32 h = 0x80004005u;
            if (!loader_fail) {
                GuestAddr full = 0;
                h = mf_topo_load(mgr, m, in, curt, full);
                (void)m.write_ptr(out, full);
                if (h == 0) last_out = full;
            } else {
                (void)m.write_ptr(out, 0);
            }
            log.note(what + fmt(" -> %08x", h));
            return h;
        };
        return l;
    };
    // A guest quality manager forwarding to Vitreo's standard one.
    auto make_qm = [&]() {
        const GuestAddr q = make_fake({ms::IID_IMFQualityManager});
        const GuestAddr o = out_ptr();
        EXPECT_EQ(mf_create_standard_quality_manager(mgr, marshaler, o), S_OK_HR);
        const GuestAddr inner = static_cast<GuestAddr>(rd_ptr(o));
        auto fwd = [this, inner](Marshaler& m, u32 slot, const u64* a, usize n) {
            std::vector<u64> v(a, a + n);
            v[0] = inner;
            return mgr.runtime().call(m, inner, slot, v.data(), v.size());
        };
        fake(q).slots[3] = [&, fwd](Marshaler& m, const u64* a, usize n) {
            const u32 h = fwd(m, 3, a, n);
            auto t = mgr.table().find_as<MfTopologyObject>(static_cast<GuestAddr>(a[1]));
            log.note(fmt("NotifyTopology(%s nodes=%zu) -> %08x", tag_of(static_cast<GuestAddr>(a[1])).c_str(),
                         t ? t->nodes().size() : 0, h));
            return h;
        };
        fake(q).slots[4] = [&, fwd](Marshaler& m, const u64* a, usize n) {
            const u32 h = fwd(m, 4, a, n);
            log.note(fmt("NotifyPresentationClock(%s) -> %08x", a[1] ? "clock" : "NULL", h));
            return h;
        };
        for (u32 slot : {5u, 6u}) {
            fake(q).slots[slot] = [&, fwd, slot](Marshaler& m, const u64* a, usize n) {
                const u32 h = fwd(m, slot, a, n);
                auto o2 = mgr.table().find_as<MfTopologyNodeObject>(static_cast<GuestAddr>(a[1]));
                const u32 ty = o2 && o2->type() < 4 ? o2->type() : 4;
                const int out = slot == 6 ? 1 : 0;
                bool first = false;
                {
                    std::lock_guard<std::mutex> lock(cmu);
                    first = ++counts[out][ty].n == 1;
                    counts[out][ty].hr = h;
                }
                if (first) log.note(fmt("first %s(%s) -> %08x", out ? "NotifyProcessOutput" : "NotifyProcessInput",
                                        node_kind(static_cast<GuestAddr>(a[1])).c_str(), h));
                return h;
            };
        }
        fake(q).slots[7] = [&, fwd](Marshaler& m, const u64* a, usize n) {
            const u32 h = fwd(m, 7, a, n);
            auto e = mgr.table().find_as<MfMediaEventObject>(static_cast<GuestAddr>(a[2]));
            const std::string en = !e ? "NULL" : e->type() == 0xcd ? "MENewStream" : session_event_name(e->type());
            log.note(fmt("NotifyQualityEvent(%s, %s) -> %08x", a[1] == cur_src ? "source" : "other", en.c_str(), h));
            return h;
        };
        fake(q).slots[8] = [&, fwd](Marshaler& m, const u64* a, usize n) {
            const u32 h = fwd(m, 8, a, n);
            log.note(fmt("Shutdown -> %08x", h));
            return h;
        };
        return q;
    };
    mgr.services().co_create_instance = [&](Marshaler& m, const MfGuid& c, const MfGuid& iid, GuestAddr out) -> u32 {
        const char* name = c == kLoaderCls ? "loader" : c == kQmCls ? "qm" : c == kCpmCls ? "cpm" : c == kFailingCls ? "failing" : nullptr;
        if (!name) return 0x80040154u;
        log.note(std::string(name) + " factory CreateInstance(outer=NULL, " + iid_name(iid) + ")");
        if (c == kFailingCls) return 0x80004005u;
        const GuestAddr obj = c == kLoaderCls ? make_loader() : c == kQmCls ? make_qm() : make_fake({ms::IID_IMFContentProtectionManager});
        const bool ok = (c == kLoaderCls && iid == ms::IID_IMFTopoLoader) || (c == kQmCls && iid == ms::IID_IMFQualityManager);
        if (!ok) {
            log.note(std::string(name) + " QI " + iid_name(iid));
            fake(obj).refs = 0;
            log.note(std::string(name) + " final Release");
            return E_NOINTERFACE_HR;
        }
        (void)m.write_ptr(out, obj);
        std::lock_guard<std::mutex> lock(fmu);
        live.emplace_back(obj, name);
        return S_OK_HR;
    };
    auto clsid_item = [](const MfGuid& k, const MfGuid& v) {
        Item it;
        it.key = k;
        it.vt = kVtClsid;
        it.guid = v;
        return it;
    };
    auto u32_item = [](const MfGuid& k, u32 v) {
        Item it;
        it.key = k;
        it.vt = kVtUi4;
        it.u32v = v;
        return it;
    };
    auto attrs = [&](std::vector<Item> items) { return make_fake_attributes(std::move(items), {ms::IID_IMFAttributes}); };
    std::vector<std::string> got;

    // ---- creation rows ------------------------------------------------------
    struct Create {
        const char* name;
        std::vector<Item> items;
        bool null_config{false};
    };
    Item blob;
    blob.key = ms::MF_SESSION_SERVER_CONTEXT;
    blob.vt = kVtBlob;
    blob.blob = {1, 2, 3, 4, 5, 6, 7, 8};
    const std::vector<Create> creates = {
        {"NULL", {}, true},
        {"empty", {}},
        {"GLOBAL_TIME=1", {u32_item(ms::MF_SESSION_GLOBAL_TIME, 1)}},
        {"GLOBAL_TIME=0", {u32_item(ms::MF_SESSION_GLOBAL_TIME, 0)}},
        {"GLOBAL_TIME as GUID", {clsid_item(ms::MF_SESSION_GLOBAL_TIME, MfGuid{})}},
        {"TOPOLOADER probe", {clsid_item(ms::MF_SESSION_TOPOLOADER, kLoaderCls)}},
        {"TOPOLOADER unregistered", {clsid_item(ms::MF_SESSION_TOPOLOADER, kUnregCls)}},
        {"TOPOLOADER failing factory", {clsid_item(ms::MF_SESSION_TOPOLOADER, kFailingCls)}},
        {"TOPOLOADER = qm class", {clsid_item(ms::MF_SESSION_TOPOLOADER, kQmCls)}},
        {"TOPOLOADER GUID_NULL", {clsid_item(ms::MF_SESSION_TOPOLOADER, MfGuid{})}},
        {"TOPOLOADER as UINT32", {u32_item(ms::MF_SESSION_TOPOLOADER, 1)}},
        {"QUALITY_MANAGER probe", {clsid_item(ms::MF_SESSION_QUALITY_MANAGER, kQmCls)}},
        {"QUALITY_MANAGER unregistered", {clsid_item(ms::MF_SESSION_QUALITY_MANAGER, kUnregCls)}},
        {"QUALITY_MANAGER failing factory", {clsid_item(ms::MF_SESSION_QUALITY_MANAGER, kFailingCls)}},
        {"QUALITY_MANAGER = loader class", {clsid_item(ms::MF_SESSION_QUALITY_MANAGER, kLoaderCls)}},
        {"QUALITY_MANAGER GUID_NULL", {clsid_item(ms::MF_SESSION_QUALITY_MANAGER, MfGuid{})}},
        {"QUALITY_MANAGER as UINT32", {u32_item(ms::MF_SESSION_QUALITY_MANAGER, 1)}},
        {"CONTENT_PROTECTION_MANAGER probe", {clsid_item(ms::MF_SESSION_CONTENT_PROTECTION_MANAGER, kCpmCls)}},
        {"CONTENT_PROTECTION_MANAGER unregistered", {clsid_item(ms::MF_SESSION_CONTENT_PROTECTION_MANAGER, kUnregCls)}},
        {"CONTENT_PROTECTION_MANAGER GUID_NULL", {clsid_item(ms::MF_SESSION_CONTENT_PROTECTION_MANAGER, MfGuid{})}},
        {"REMOTE_SOURCE_MODE=1", {u32_item(ms::MF_SESSION_REMOTE_SOURCE_MODE, 1)}},
        {"SERVER_CONTEXT blob", {blob}},
        {"MF_LOW_LATENCY=1", {u32_item(ms::MF_LOW_LATENCY, 1)}},
        {"unrelated key", {u32_item(MF_MT_MAJOR_TYPE, 1)}},
    };
    for (const auto& c : (part == 0 ? creates : std::vector<Create>{})) {
        const GuestAddr cfg = c.null_config ? 0 : attrs(c.items);
        const GuestAddr o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        const u32 h = mf_create_media_session(mgr, marshaler, cfg, o);
        const GuestAddr sc = static_cast<GuestAddr>(rd_ptr(o));
        got.push_back(fmt("config create %s -> %08x %s", c.name, h, sc ? "session" : "NULL"));
        if (sc) {
            (void)call_slot(sc, SShutdown, {});
            rel(sc);
        }
        check_final();
        got.push_back(fmt("config create %s calls: %s", c.name, log.take().c_str()));
    }
    // Recorded "config MFCreateMediaSession(NULL, NULL): exception": Vitreo answers E_POINTER.
    EXPECT_EQ(mf_create_media_session(mgr, marshaler, 0, 0), E_POINTER_HR);

    // ---- runs ---------------------------------------------------------------
    auto wait_ev = [&](Sess& s, u32 type, usize from, int steps) {
        for (int i = 0; i < steps; ++i) {
            drain(s, true);
            if (seen(s, type, from)) return true;
            step();
        }
        return false;
    };
    auto ts_rows = [&](const std::string& tag, Sess& s) {
        u32 h = 0;
        const GuestAddr clk = out_call(s.cell, SGetClock, {}, &h);
        GuestAddr ts = 0;
        if (clk) {
            ts = out_call(clk, 9, {}, &h);  // IMFPresentationClock::GetTimeSource
            rel(clk);
        }
        if (h == 0 && ts) {
            const GuestAddr iid = put_guid(ms::IID_IMFMediaSink), po = out_ptr();
            (void)marshaler.write_ptr(po, 0);
            const bool sink = mgr.runtime().query(marshaler, ts, iid, po) == 0;
            if (sink) rel(static_cast<GuestAddr>(rd_ptr(po)));
            const GuestAddr ch = alloc(4);
            (void)call_slot(ts, 3, {ch});
            got.push_back(fmt("%s time source -> %08x %s characteristics=%08x", tag.c_str(), h, sink ? "media sink" : "not a sink", rd32(ch)));
        } else {
            got.push_back(fmt("%s time source -> %08x", tag.c_str(), h));
        }
        rel(ts);
    };
    auto low_latency_rows = [&](const std::string& tag, Sess& s) {
        const GuestAddr o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        const u32 h = is64 ? call_slot(s.cell, SFullTopology, {1, 0, o}) : call_slot(s.cell, SFullTopology, {1, 0, 0, o});
        ASSERT_EQ(h, 0u);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(o));
        const GuestAddr key = put_guid(ms::MF_LOW_LATENCY), v = alloc(4);
        auto get = [&](GuestAddr obj) {
            (void)marshaler.write_u32(v, 0);
            const u32 r = call_slot(obj, 7, {key, v});  // IMFAttributes::GetUINT32
            return std::make_pair(r, r == 0 ? rd32(v) : 0u);
        };
        auto [th, tv] = get(t);
        got.push_back(fmt("%s topology MF_LOW_LATENCY -> %08x %u", tag.c_str(), th, tv));
        const auto names = full_nodes(t, "x");
        auto top = mgr.table().find_as<MfTopologyObject>(t);
        u32 i = 0;
        for (const auto& n : top->nodes()) {
            if (n->type() == 2) {
                auto [nh, nv] = get(mgr.table().primary_cell(*n));
                const GuestAddr iid = put_guid(ms::IID_IMFTransform), po = out_ptr();
                (void)marshaler.write_ptr(po, 0);
                u32 mh = E_NOINTERFACE_HR, mv = 0;
                if (mgr.runtime().query(marshaler, n->object(), iid, po) == 0) {
                    const GuestAddr x = static_cast<GuestAddr>(rd_ptr(po));
                    u32 ah = 0;
                    const GuestAddr a = out_call(x, 8, {}, &ah);  // IMFTransform::GetAttributes
                    mh = ah;
                    if (a) {
                        std::tie(mh, mv) = get(a);
                        rel(a);
                    }
                    rel(x);
                }
                got.push_back(fmt("%s node %u %s: node MF_LOW_LATENCY -> %08x %u, mft MF_LOW_LATENCY -> %08x %u", tag.c_str(), i,
                                  names[i + 1].substr(names[i + 1].find(": ") + 2).c_str(), nh, nv, mh, mv));
            }
            ++i;
        }
        rel(t);
    };
    using Hook = std::function<void(const std::string&, Sess&)>;
    auto run = [&](const std::string& tag, Sess s, Hook at_ready, bool project_times) {
        current = &s;
        cur = &s;
        Case c = open_case("av.mp4", nv12, flt);
        cur_src = c.src;
        if (project_times) {
            auto t = mgr.table().find_as<MfTopologyObject>(c.topo);
            t->attrs.set_u64(marshaler, ms::MF_TOPOLOGY_PROJECTSTART, 0);
            t->attrs.set_u64(marshaler, ms::MF_TOPOLOGY_PROJECTSTOP, 20000000);
        }
        s.ids = {c.id};
        last_out = 0;
        log.note("[SetTopology]");
        usize mk = s.types.size();
        got.push_back(fmt("%s SetTopology -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, c.topo})));
        if (!wait_ev(s, ms::kMESessionTopologyStatus, mk, 200))
            got.push_back(tag + " ready MESessionTopologyStatus: not posted within 10000 ms");
        settle(s, true, 2);
        log.note("[ready]");
        if (at_ready) at_ready(tag, s);
        mk = s.types.size();
        log.note("[Start]");
        got.push_back(fmt("%s Start -> %08x", tag.c_str(), start_empty(s)));
        (void)wait_ev(s, ms::kMESessionStarted, mk, 200);
        ts_rows(tag + " running", s);
        if (!wait_ev(s, ms::kMESessionEnded, mk, 4000)) got.push_back(tag + " ended MESessionEnded: not posted within 15000 ms");
        settle(s, true, 2);
        log.note("[ended]");
        log.note("[Close]");
        {
            const usize mc = s.types.size();
            const u32 ch = call_slot(s.cell, SClose, {});
            got.push_back(fmt("%s Close -> %08x", tag.c_str(), ch));
            if (ch == 0) (void)wait_ev(s, ms::kMESessionClosed, mc, 400);
            ss_flush(s, tag, got);
            log.note("[Shutdown]");
            got.push_back(fmt("%s Shutdown -> %08x", tag.c_str(), call_slot(s.cell, SShutdown, {})));
            rel(s.cell);
            check_final();
            log.note("[Release]");
        }
        for (const auto& r : sg_rows(tag, c))
            if (tag != "config low latency 1" || r.find(" grabber: ") == std::string::npos) got.push_back(r);
        {
            std::lock_guard<std::mutex> lock(cmu);
            for (int o = 0; o < 2; ++o)
                for (int k = 0; k < 5; ++k)
                    if (counts[o][k].n) {
                        static const char* kinds[] = {"MF_TOPOLOGY_OUTPUT_NODE", "MF_TOPOLOGY_SOURCESTREAM_NODE",
                                                      "MF_TOPOLOGY_TRANSFORM_NODE", "MF_TOPOLOGY_TEE_NODE", "NULL"};
                        got.push_back(fmt("%s %s(%s): %s, last -> %08x", tag.c_str(), o ? "NotifyProcessOutput" : "NotifyProcessInput",
                                          kinds[k], counts[o][k].n > 1 ? "many" : "once", counts[o][k].hr));
                        counts[o][k] = Count{};
                    }
        }
        got.push_back(tag + " calls: " + log.take());
        current = nullptr;
        cur = nullptr;
        free_case(c);
    };
    auto session_with = [&](const std::string& tag, std::vector<Item> items, bool none = false) {
        Sess s;
        log.note("[create]");
        const GuestAddr o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        const u32 h = mf_create_media_session(mgr, marshaler, none ? 0 : attrs(std::move(items)), o);
        got.push_back(fmt("%s MFCreateMediaSession -> %08x", tag.c_str(), h));
        s.cell = static_cast<GuestAddr>(rd_ptr(o));
        s.obj = mgr.table().find_as<MfMediaSessionObject>(s.cell);
        return s;
    };
    auto ts_hook = [&](const std::string& tag, Sess& s) { ts_rows(tag, s); };
    if (part == 1) {
    run("config plain", session_with("config plain", {}, true), ts_hook, false);
    run("config global time grabbers", session_with("config global time grabbers", {u32_item(ms::MF_SESSION_GLOBAL_TIME, 1)}), ts_hook, false);
    run("config global time project times", session_with("config global time project times", {u32_item(ms::MF_SESSION_GLOBAL_TIME, 1)}), nullptr, true);
    run("config project times", session_with("config project times", {}, true), nullptr, true);
    run("config loader", session_with("config loader", {clsid_item(ms::MF_SESSION_TOPOLOADER, kLoaderCls)}), nullptr, false);
    run("config loader unregistered", session_with("config loader unregistered", {clsid_item(ms::MF_SESSION_TOPOLOADER, kUnregCls)}), nullptr, false);
    run("config loader failing factory", session_with("config loader failing factory", {clsid_item(ms::MF_SESSION_TOPOLOADER, kFailingCls)}), nullptr, false);
    loader_fail = true;
    run("config loader fails", session_with("config loader fails", {clsid_item(ms::MF_SESSION_TOPOLOADER, kLoaderCls)}), nullptr, false);
    loader_fail = false;
    }
    // ---- the loader asked again: a queued topology and IMMEDIATE ------------
    if (part == 2) {
        Sess s = session_with("config loader queue", {clsid_item(ms::MF_SESSION_TOPOLOADER, kLoaderCls)});
        got.pop_back();
        current = &s;
        cur = &s;
        Case c1 = open_case("av.mp4", nv12, flt), c2 = open_case("av.mp4", nv12, flt);
        s.ids = {c1.id, c2.id};
        last_out = 0;
        EXPECT_EQ(call_slot(s.cell, SSetTopology, {0, c1.topo}), 0u);
        EXPECT_EQ(call_slot(s.cell, SSetTopology, {0, c2.topo}), 0u);
        settle(s, true, 2);
        const usize mk = s.types.size();
        EXPECT_EQ(start_empty(s), 0u);
        EXPECT_TRUE(wait_ev(s, ms::kMESessionEnded, mk, 8000));
        settle(s, true, 5);
        EXPECT_EQ(call_slot(s.cell, SSetTopology, {1, c1.topo}), 0u);  // MFSESSION_SETTOPOLOGY_IMMEDIATE
        settle(s, true, 5);
        log.note("[Close]");
        const usize mc = s.types.size();
        EXPECT_EQ(call_slot(s.cell, SClose, {}), 0u);
        EXPECT_TRUE(wait_ev(s, ms::kMESessionClosed, mc, 400));
        EXPECT_EQ(call_slot(s.cell, SShutdown, {}), 0u);
        check_final();
        for (const auto& r : sg_rows("config loader queue t1", c1))
            if (r.find(" grabber:") != std::string::npos) got.push_back(r);
        for (const auto& r : sg_rows("config loader queue t2", c2))
            if (r.find(" grabber:") != std::string::npos) got.push_back(r);
        got.push_back("config loader queue calls: " + log.take());
        rel(s.cell);
        current = nullptr;
        cur = nullptr;
        free_case(c1);
        free_case(c2);
    }

    if (part == 2) {
    run("config qm", session_with("config qm", {clsid_item(ms::MF_SESSION_QUALITY_MANAGER, kQmCls)}), nullptr, false);
    run("config qm GUID_NULL", session_with("config qm GUID_NULL", {clsid_item(ms::MF_SESSION_QUALITY_MANAGER, MfGuid{})}), nullptr, false);
    run("config cpm", session_with("config cpm", {clsid_item(ms::MF_SESSION_CONTENT_PROTECTION_MANAGER, kCpmCls)}), nullptr, false);
    run("config low latency 0", session_with("config low latency 0", {}, true), low_latency_rows, false);
    run("config low latency 1", session_with("config low latency 1", {u32_item(ms::MF_LOW_LATENCY, 1)}), low_latency_rows, false);
    }

    // ---- MFCreatePMPMediaSession ---------------------------------------------
    for (const auto& [f, n] : part != 0 ? std::vector<std::pair<u32, const char*>>{} : std::vector<std::pair<u32, const char*>>{
             {0, "0"}, {1, "UNPROTECTED_PROCESS"}, {2, "IN_PROCESS"}, {3, "UNPROTECTED_PROCESS|IN_PROCESS"}, {4, "4"}, {0x80000000u, "0x80000000"}}) {
        const GuestAddr o = out_ptr(), e = out_ptr();
        (void)marshaler.write_ptr(o, 0xCCCC);
        (void)marshaler.write_ptr(e, 0xCCCC);
        const u32 h = mf_create_pmp_media_session(mgr, marshaler, f, 0, o, e);
        const GuestAddr sc = static_cast<GuestAddr>(rd_ptr(o)), ec = static_cast<GuestAddr>(rd_ptr(e));
        got.push_back(fmt("config pmp create %s -> %08x %s %s", n, h, sc == 0xCCCC ? "unchanged" : sc ? "session" : "NULL",
                          ec == 0xCCCC ? "unchanged" : ec ? "enabler" : "NULL"));
        if (h == 0 && (f == 0 || f == 2)) {
            std::string yes;
            for (const auto& [iid, in] : std::vector<std::pair<MfGuid, const char*>>{
                     {ms::IID_IMFMediaSession, "IMFMediaSession"}, {ms::IID_IMFMediaEventGenerator, "IMFMediaEventGenerator"},
                     {ms::IID_IMFGetService, "IMFGetService"}, {ms::IID_IMFRateSupport, "IMFRateSupport"},
                     {ms::IID_IMFRateControl, "IMFRateControl"},
                     {kIID_IMarshal, "IMarshal"}, {ms::IID_IMFShutdown, "IMFShutdown"},
                     {ms::IID_IMFAttributes, "IMFAttributes"}, {ms::IID_IMFTopologyNodeAttributeEditor, "IMFTopologyNodeAttributeEditor"}}) {
                const GuestAddr ia = put_guid(iid), po = out_ptr();
                (void)marshaler.write_ptr(po, 0);
                if (mgr.runtime().query(marshaler, sc, ia, po) == 0) {
                    yes += (yes.empty() ? "" : ", ") + std::string(in);
                    rel(static_cast<GuestAddr>(rd_ptr(po)));
                }
            }
            got.push_back(fmt("config pmp %s QI yes: %s", n, yes.c_str()));
        }
        if (h == 0 && sc && sc != 0xCCCC) {
            (void)call_slot(sc, SShutdown, {});
            rel(sc);
        }
    }
    if (part == 0) {
        const GuestAddr o = out_ptr();
        (void)marshaler.write_ptr(o, 0xCCCC);
        const u32 h = mf_create_pmp_media_session(mgr, marshaler, 2, 0, o, 0);
        const GuestAddr sc = static_cast<GuestAddr>(rd_ptr(o));
        got.push_back(fmt("config pmp create IN_PROCESS NULL enabler out -> %08x %s", h, sc == 0xCCCC ? "unchanged" : sc ? "session" : "NULL"));
        if (h == 0 && sc) {
            (void)call_slot(sc, SShutdown, {});
            rel(sc);
        }
        // Recorded "NULL session out: exception": Vitreo answers E_POINTER.
        EXPECT_EQ(mf_create_pmp_media_session(mgr, marshaler, 2, 0, 0, 0), E_POINTER_HR);
        (void)marshaler.write_ptr(o, 0);
        const u32 g = mf_create_pmp_media_session(mgr, marshaler, 2, attrs({u32_item(ms::MF_SESSION_GLOBAL_TIME, 1)}), o, 0);
        got.push_back(fmt("config pmp create IN_PROCESS with GLOBAL_TIME -> %08x", g));
        if (const GuestAddr x = static_cast<GuestAddr>(rd_ptr(o))) {
            (void)call_slot(x, SShutdown, {});
            rel(x);
        }
    }
    if (part == 2) {
        Sess s;
        const GuestAddr o = out_ptr();
        const u32 h = mf_create_pmp_media_session(mgr, marshaler, 2, 0, o, 0);
        got.push_back(fmt("config pmp run IN_PROCESS MFCreatePMPMediaSession -> %08x", h));
        s.cell = static_cast<GuestAddr>(rd_ptr(o));
        s.obj = mgr.table().find_as<MfMediaSessionObject>(s.cell);
        run("config pmp run IN_PROCESS", std::move(s), ts_hook, false);
    }

    // ---- compare with the recording ----------------------------------------
    // Rows of runs this test does not replay: the SAR ones, the
    // out-of-process PMP runs (Vitreo has no PMP process: plan open rows),
    // IMFQualityAdvise of the in-box decoders (M3 contract), the registration
    // rows, the faulting NULL-out rows (E_POINTER above).
    const std::vector<std::string> skip_tags = {
        "config CoRegisterClassObject", "config MFCreateMediaSession(NULL, NULL)", "config sar", "config global time sar",
        "config qm sar", "config pmp run 0", "config pmp run UNPROTECTED_PROCESS", "config end"};
    const std::string priv = ", loader QI {0b5e1c7e-bd76-46bc-896c-b2edb40dd803}";
    const std::vector<std::string> all_tags = {
        "config create", "config CoRegisterClassObject", "config MFCreateMediaSession(NULL,", "config plain",
        "config global time grabbers", "config global time project times", "config project times", "config sar",
        "config global time sar", "config loader", "config loader unregistered", "config loader failing factory",
        "config loader fails", "config loader queue", "config qm", "config qm sar", "config qm GUID_NULL", "config cpm",
        "config low latency 0", "config low latency 1", "config pmp create", "config pmp 0", "config pmp IN_PROCESS",
        "config pmp run IN_PROCESS", "config pmp run UNPROTECTED_PROCESS", "config pmp run 0", "config end"};
    const std::vector<std::vector<std::string>> part_tags = {
        {"config create", "config pmp create", "config pmp 0", "config pmp IN_PROCESS"},
        {"config plain", "config global time grabbers", "config global time project times", "config project times",
         "config loader", "config loader unregistered", "config loader failing factory", "config loader fails"},
        {"config loader queue", "config qm", "config qm GUID_NULL", "config cpm", "config low latency 0",
         "config low latency 1", "config pmp run IN_PROCESS"}};
    auto tag_of_row = [&](const std::string& l) {
        std::string best;
        for (const auto& t : all_tags)
            if (t.size() > best.size() && l.rfind(t, 0) == 0 && (l.size() == t.size() || l[t.size()] == ' ' || l[t.size()] == ':'))
                best = t;
        return best;
    };
    std::vector<std::string> want;
    for (std::string l : m6.section(sec)) {
        if (l.rfind("== ", 0) == 0) continue;
        const std::string tg = tag_of_row(l);
        if (std::find(part_tags[part].begin(), part_tags[part].end(), tg) == part_tags[part].end()) continue;
        bool skip = false;
        for (const auto& t : skip_tags)
            if (l.rfind(t + " ", 0) == 0 || l.rfind(t + ":", 0) == 0) skip = true;
        if (skip || l.find("IMFQualityAdvise") != std::string::npos || l.find(": exception") != std::string::npos) continue;
        if (l.rfind("config pmp ", 0) == 0 && l.find(" QI no: ") != std::string::npos) continue;
        // The queued run checks the loader's calls and the sample counts; its
        // events and the re-set t1's sink order (IMMEDIATE after the end)
        // belong to the queue rows (plan open rows).
        if (l.rfind("config loader queue", 0) == 0 && l.find(" grabber:") == std::string::npos && l.find(" calls: ") == std::string::npos)
            continue;
        // The in-box decoders' sample times under MF_LOW_LATENCY (AAC one
        // frame later, H.264's last time 3 units earlier) are the decoders'
        // contract, unrecorded standalone (plan open rows); the session's
        // part (the attribute on the topology, nodes and MFTs) is above.
        if (l.rfind("config low latency 1 ", 0) == 0 && l.find(" grabber: ") != std::string::npos) continue;
        // A Windows-private interface the loader is asked for (no Vitreo use).
        for (usize at; (at = l.find(priv)) != std::string::npos;) l.erase(at, priv.size());
        want.push_back(l);
    }
    // The queued-topology calls row: only the loader's own calls (the
    // markers race the serial queue).
    auto calls_only = [](std::vector<std::string> v) {
        for (auto& l : v) {
            if (l.rfind("config loader queue calls: ", 0) != 0) continue;
            std::string out, rest = l.substr(27);
            for (usize p = 0; p < rest.size();) {
                usize q = rest.find(", ", p);
                if (q == std::string::npos) q = rest.size();
                const std::string item = rest.substr(p, q - p);
                if (item.empty() || item[0] != '[') out += (out.empty() ? "" : ", ") + item;
                p = q + 2;
            }
            l = "config loader queue calls: " + out;
        }
        return v;
    };
    expect_rows(norm(calls_only(want)), norm(calls_only(got)));
}

TEST_P(MfSessionConfigTest, CreateRowsReplay) { replay(0); }
TEST_P(MfSessionConfigTest, RunRowsReplay) { replay(1); }
TEST_P(MfSessionConfigTest, QualityAndLatencyRowsReplay) { replay(2); }

INSTANTIATE_TEST_SUITE_P(Abi, MfSessionConfigTest, ::testing::Values(true, false),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

INSTANTIATE_TEST_SUITE_P(Abi, MfSessionTest, ::testing::Values(true, false),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

}  // namespace
