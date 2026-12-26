// The renderers inside a Media Session, replaying
// mf_m6_session_probe{64,32}.expected == SAR session (winoracle-gpu: a.m4a
// into a SAR activate on a 44.1 kHz stereo endpoint) in the probe's order
// (tools/oracle_probe/mf_m6_renderer_sections.c rp_sar_session_body).
#include "evr_probe_presenter.hpp"
#include "mf_renderer_session_fixture.hpp"
#include "winapi/media/mf/mf_transform_protocol.hpp"
#include "winapi/media/mfplat/mf_dxgi_guids.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "vitreo/com_iids.hpp"
#include "vitreo/graphics_iids.hpp"

#include <map>
#include <mutex>


namespace vitreo::winapi::mfsessiontest {
namespace {

class MfSarSessionTest : public MfRendererSessionTest {};

TEST_P(MfSarSessionTest, SarSessionRowsReplay) {
    // The recorded endpoint: "renderer input type ... 44100", "GetChannelCount 2".
    attach_audio(44100, 2, 0x3);
    const GuestAddr ao = out_ptr();
    ASSERT_EQ(mf_create_audio_renderer_activate(mgr, marshaler, ao), S_OK_HR);
    const GuestAddr act = static_cast<GuestAddr>(rd_ptr(ao));
    std::vector<std::string> got;
    {
        Sess s = make_session();
        current = &s;
        RpCase c = rp_partial("a.m4a", 0, act);
        const std::string tag = "sar session";
        usize mk = s.types.size();
        got.push_back(fmt("%s SetTopology -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, c.topo})));
        ASSERT_TRUE(run_until(s, ms::kMESessionTopologyStatus, mk, true));
        quiet(s);
        auto time_source_rows = [&](const std::string& t) {
            u32 h = 0;
            const GuestAddr clk = out_call(s.cell, SGetClock, {}, &h);
            got.push_back(fmt("%s GetClock -> %08x", t.c_str(), h));
            const GuestAddr pc = clk ? rqi(clk, ms::IID_IMFPresentationClock) : 0;
            GuestAddr ts = 0;
            if (pc) {
                ts = out_call(pc, 9 /* GetTimeSource */, {}, &h);
                got.push_back(fmt("%s clock GetTimeSource -> %08x", t.c_str(), h));
                const GuestAddr ch = alloc(4);
                (void)marshaler.write_u32(ch, 0xCCCCCCCCu);
                const u32 x = call_slot(pc, 3, {ch});
                got.push_back(fmt("%s clock GetClockCharacteristics -> %08x %s", t.c_str(), x,
                                  x == 0 ? std::to_string(rd32(ch)).c_str() : "unchanged"));
            }
            if (ts) {
                u32 qh = 0;
                const GuestAddr sink = rqi(ts, ms::IID_IMFMediaSink, &qh);
                got.push_back(fmt("%s time source is a media sink -> %08x %s", t.c_str(), qh, sink ? "yes" : "no"));
                const GuestAddr ch = alloc(4);
                (void)marshaler.write_u32(ch, 0xCCCCCCCCu);
                const u32 x = call_slot(ts, 3, {ch});
                got.push_back(fmt("%s time source GetClockCharacteristics -> %08x %s", t.c_str(), x,
                                  x == 0 ? std::to_string(rd32(ch)).c_str() : "unchanged"));
                const GuestAddr under = out_call(ts, 8, {}, &h);
                got.push_back(fmt("%s time source GetUnderlyingClock -> %08x", t.c_str(), h));
                rel(under);
                rel(sink);
            }
            rel(ts);
            rel(pc);
            rel(clk);
        };
        time_source_rows(tag + " ready");
        {
            const std::string t = tag + " ready";
            u32 h = 0;
            const GuestAddr sv = get_service(s.cell, ms::MR_POLICY_VOLUME_SERVICE, ms::IID_IMFSimpleAudioVolume, h);
            got.push_back(fmt("%s MR_POLICY_VOLUME_SERVICE -> %08x", t.c_str(), h));
            if (sv) {
                const GuestAddr v = put_f(-1.0f), mu = alloc(4);
                (void)marshaler.write_u32(mu, 7);
                const u32 a = call_slot(sv, 4, {v});
                got.push_back(fmt("%s GetMasterVolume set -> %08x %d", t.c_str(), a, rdf(v) > 0.0f ? 1 : 0));
                const u32 b = call_slot(sv, 6, {mu});
                got.push_back(fmt("%s GetMute -> %08x %u", t.c_str(), b, rd32(mu)));
                rel(sv);
            }
            const GuestAddr av = get_service(s.cell, ms::MR_STREAM_VOLUME_SERVICE, ms::IID_IMFAudioStreamVolume, h);
            got.push_back(fmt("%s MR_STREAM_VOLUME_SERVICE -> %08x", t.c_str(), h));
            if (av) {
                const GuestAddr n = alloc(4), v = put_f(-1.0f);
                (void)marshaler.write_u32(n, 0xCCCC);
                const u32 a = call_slot(av, 3, {n});
                got.push_back(fmt("%s GetChannelCount -> %08x %u", t.c_str(), a, rd32(n)));
                const u32 b = call_slot(av, 5, {0, v});
                got.push_back(fmt("%s GetChannelVolume(0) -> %08x %s", t.c_str(), b, f3(rdf(v)).c_str()));
                rel(av);
            }
            const GuestAddr ap = get_service(s.cell, ms::MR_AUDIO_POLICY_SERVICE, ms::IID_IMFAudioPolicy, h);
            got.push_back(fmt("%s MR_AUDIO_POLICY_SERVICE -> %08x", t.c_str(), h));
            rel(ap);
        }
        rate_rows(s, tag, got);
        full_topology(s, tag, got);
        mk = s.types.size();
        got.push_back(fmt("%s Start -> %08x", tag.c_str(), start_empty(s)));
        ASSERT_TRUE(run_until(s, ms::kMESessionStarted, mk, true));
        time_source_rows(tag + " running");
        mk = s.types.size();
        got.push_back(fmt("%s Pause -> %08x", tag.c_str(), call_slot(s.cell, SPause, {})));
        ASSERT_TRUE(wait_still(s, ms::kMESessionPaused, mk));
        set_rate(s, tag + " paused", 2.0f, got);
        set_rate(s, tag + " paused", 0.5f, got);
        set_rate(s, tag + " paused", 1.0f, got);
        mk = s.types.size();
        got.push_back(fmt("%s Start(current) from pause -> %08x", tag.c_str(), start_empty(s)));
        ASSERT_TRUE(wait_still(s, ms::kMESessionStarted, mk));
        mk = s.types.size();
        got.push_back(fmt("%s Start(0.2 s) running -> %08x", tag.c_str(), start_i8(s, 2000000)));
        ASSERT_TRUE(run_until(s, ms::kMESessionStarted, mk, true));
        mk = s.types.size();
        if (!run_until(s, ms::kMESessionEnded, mk, true)) {
            for (auto& r : got) std::printf("GOT %s\n", r.c_str());
            for (auto& r : s.rows) std::printf("EV %s\n", r.c_str());
            FAIL();
        }
        quiet(s);
        mk = s.types.size();
        got.push_back(fmt("%s Stop -> %08x", tag.c_str(), call_slot(s.cell, SStop, {})));
        ASSERT_TRUE(run_until(s, ms::kMESessionStopped, mk, true));
        ss_flush(s, tag, got);
        ss_close(s, tag, got);
        current = nullptr;
        rel(s.cell);
        s.obj.reset();
        rp_free(c);
    }
    rel(act);
    detach_audio();
    expect_rows(m6.section("SAR session"), got);
}

class MfEvrSessionTest : public MfRendererSessionTest {
protected:
    /// The wrapper's modes (tools/oracle_probe/mf_m6_renderer_sections.c
    /// SWD_ANSWER / SWD_D3D).
    enum : int { kSwdAnswer = 1, kSwdD3D = 2, kSwdMore = 64, kSwdBag = 128, kSwdVpc = 256, kSwdClockOk = 512, kSwdQval = 1024, kSwdSlow = 2048, kSwdAct = 4096, kSwdLock1 = 8192, kSwdLock0 = 16384 };
    /// sw_session_run: @p section of mf_m6_session_probe, rows tagged @p tag.
    void sw_session_replay(const std::string& tag, int mode, const char* section);
    /// sac_run (== Session attribute copy): @p ps 0 no IPropertyStore, 1 an
    /// empty store, 2 MFPKEY_EXATTRIBUTE_SUPPORTED VARIANT_TRUE, 3 VARIANT_FALSE.
    void attribute_copy_run(const std::string& tag, int ps, std::vector<std::string>& got);
    // IMFVideoDisplayControl (evr.h).
    enum : u32 { DcNative = 3, DcGetPos = 6, DcSetPos = 5, DcGetMode = 8, DcGetWindow = 10, DcRepaint = 11, DcImage = 12 };
    /// rp_display_rows.
    void display_rows(const std::string& t, GuestAddr dc, std::vector<std::string>& got) {
        GuestAddr n = alloc(8), ar = alloc(8);
        for (GuestAddr a : {n, ar}) (void)marshaler.write_u64(a, ~0ull);
        u32 h = call_slot(dc, DcNative, {n, ar});
        got.push_back(fmt("%s GetNativeVideoSize -> %08x %dx%d ar %dx%d", t.c_str(), h, static_cast<i32>(rd32(n)),
                          static_cast<i32>(rd32(n + 4)), static_cast<i32>(rd32(ar)), static_cast<i32>(rd32(ar + 4))));
        const GuestAddr src = alloc(16), dst = alloc(16);
        for (u32 i = 0; i < 4; ++i) {
            const float m1 = -1.0f;
            u32 b = 0;
            std::memcpy(&b, &m1, 4);
            (void)marshaler.write_u32(src + 4 * i, b);
            (void)marshaler.write_u32(dst + 4 * i, 0xFFFFFFFFu);
        }
        h = call_slot(dc, DcGetPos, {src, dst});
        got.push_back(fmt("%s GetVideoPosition -> %08x src %s,%s,%s,%s dst %d,%d,%d,%d", t.c_str(), h, f3(rdf(src)).c_str(),
                          f3(rdf(src + 4)).c_str(), f3(rdf(src + 8)).c_str(), f3(rdf(src + 12)).c_str(),
                          static_cast<i32>(rd32(dst)), static_cast<i32>(rd32(dst + 4)), static_cast<i32>(rd32(dst + 8)),
                          static_cast<i32>(rd32(dst + 12))));
        const GuestAddr mode = alloc(4);
        (void)marshaler.write_u32(mode, 0xCCCCCCCCu);
        h = call_slot(dc, DcGetMode, {mode});
        got.push_back(fmt("%s GetAspectRatioMode -> %08x %u", t.c_str(), h, rd32(mode)));
        const GuestAddr w = out_ptr();
        (void)marshaler.write_ptr(w, 1);
        h = call_slot(dc, DcGetWindow, {w});
        const u64 got_w = rd_ptr(w);
        got.push_back(fmt("%s GetVideoWindow -> %08x %s", t.c_str(), h,
                          got_w == kVideoWindow ? "probe window" : (got_w ? "other" : "null")));
    }
    /// rp_image_row.
    void image_row(const std::string& t, GuestAddr dc, std::vector<std::string>& got) {
        const GuestAddr bih = alloc(40), dib = out_ptr(), cb = alloc(4), ts = alloc(8);
        for (u32 i = 0; i < 40; i += 4) (void)marshaler.write_u32(bih + i, 0);
        (void)marshaler.write_u32(bih, 40);
        (void)marshaler.write_ptr(dib, 0);
        (void)marshaler.write_u32(cb, 0);
        (void)marshaler.write_u64(ts, static_cast<u64>(-7));
        const u32 h = call_slot(dc, DcImage, {bih, dib, cb, ts});
        const i64 tv = static_cast<i64>(rd64(ts));
        got.push_back(fmt("%s GetCurrentImage -> %08x %dx%d bits %u comp %u image %u cb %u ts %s", t.c_str(), h,
                          static_cast<i32>(rd32(bih + 4)), static_cast<i32>(rd32(bih + 8)), rd32(bih + 12) >> 16,
                          rd32(bih + 16), rd32(bih + 20), rd32(cb), tv == -7 ? "unchanged" : (tv >= 0 ? "set" : "negative")));
        // The DIB is CoTaskMemAlloc'd for the caller; the test's guest heap is torn down with the fixture.
    }
};

TEST_P(MfEvrSessionTest, EvrSessionRowsReplay) {
    attach_video();
    const GuestAddr ao = out_ptr();
    ASSERT_EQ(mf_create_video_renderer_activate(mgr, marshaler, kVideoWindow, ao), S_OK_HR);
    const GuestAddr act = static_cast<GuestAddr>(rd_ptr(ao));
    std::vector<std::string> got;
    {
        got.push_back("evr session probe window: created");
        Sess s = make_session();
        current = &s;
        RpCase c = rp_partial("v.mp4", act, 0);
        const std::string tag = "evr session";
        usize mk = s.types.size();
        got.push_back(fmt("%s SetTopology -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, c.topo})));
        ASSERT_TRUE(run_until(s, ms::kMESessionTopologyStatus, mk, true));
        quiet(s);
        u32 h = 0;
        const GuestAddr dc = get_service(s.cell, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, h);
        got.push_back(fmt("%s display control before Start -> %08x", tag.c_str(), h));
        if (dc) display_rows(tag + " ready", dc, got);
        if (dc) image_row(tag + " ready", dc, got);
        rate_rows(s, tag, got);
        full_topology(s, tag, got);
        mk = s.types.size();
        got.push_back(fmt("%s Start -> %08x", tag.c_str(), start_empty(s)));
        ASSERT_TRUE(run_until(s, ms::kMESessionStarted, mk, true));
        // The probe's ss_settle(300): 300 ms of (virtual) playing time.
        for (int i = 0; i < 15; ++i) step();
        quiet(s);
        EXPECT_GT(frames_presented.load(), 0);
        if (dc) display_rows(tag + " running", dc, got);
        mk = s.types.size();
        got.push_back(fmt("%s Pause -> %08x", tag.c_str(), call_slot(s.cell, SPause, {})));
        ASSERT_TRUE(wait_still(s, ms::kMESessionPaused, mk));
        if (dc) {
            got.push_back(fmt("%s RepaintVideo paused -> %08x", tag.c_str(), call_slot(dc, DcRepaint, {})));
            image_row(tag + " paused", dc, got);
            // SetWindowPos(500x400): a 480x360 client area.
            resize_video_window(480, 360);
            const GuestAddr dst = alloc(16);
            (void)marshaler.write_u32(dst, 0);
            (void)marshaler.write_u32(dst + 4, 0);
            (void)marshaler.write_u32(dst + 8, 480);
            (void)marshaler.write_u32(dst + 12, 360);
            got.push_back(fmt("%s SetVideoPosition(NULL, 480x360) -> %08x", tag.c_str(), call_slot(dc, DcSetPos, {0, dst})));
            display_rows(tag + " resized", dc, got);
        }
        set_rate(s, tag + " paused", 2.0f, got);
        mk = s.types.size();
        got.push_back(fmt("%s Start(0.5 s) from pause -> %08x", tag.c_str(), start_i8(s, 5000000)));
        ASSERT_TRUE(run_until(s, ms::kMESessionStarted, mk, true));
        mk = s.types.size();
        ASSERT_TRUE(run_until(s, ms::kMESessionEnded, mk, true));
        quiet(s);
        if (dc) {
            display_rows(tag + " ended", dc, got);
            image_row(tag + " ended", dc, got);
            got.push_back(fmt("%s RepaintVideo ended -> %08x", tag.c_str(), call_slot(dc, DcRepaint, {})));
        }
        set_rate(s, tag + " stopped", 1.0f, got);
        mk = s.types.size();
        got.push_back(fmt("%s Stop -> %08x", tag.c_str(), call_slot(s.cell, SStop, {})));
        ASSERT_TRUE(run_until(s, ms::kMESessionStopped, mk, true));
        if (dc) image_row(tag + " stopped", dc, got);
        mk = s.types.size();
        got.push_back(fmt("%s Start(0) again -> %08x", tag.c_str(), start_i8(s, 0)));
        ASSERT_TRUE(run_until(s, ms::kMESessionEnded, mk, true));
        quiet(s);
        ss_flush(s, tag, got);
        ss_close(s, tag, got);
        if (dc) {
            got.push_back(fmt("%s RepaintVideo after session Shutdown -> %08x", tag.c_str(), call_slot(dc, DcRepaint, {})));
            display_rows(tag + " after session Shutdown", dc, got);
            rel(dc);
        }
        current = nullptr;
        rel(s.cell);
        s.obj.reset();
        rp_free(c);
    }
    rel(act);
    detach_video();
    EXPECT_GT(frames_presented.load(), 0);
    // An attribute store's order is not part of its contract: each run of
    // one store's attribute rows compares as a set.
    auto normalize = [](std::vector<std::string> v) {
        auto store = [](const std::string& r) -> std::string {
            for (const char* k : {" attrs ", " renderer input type "}) {
                const auto at = r.find(k);
                if (at != std::string::npos && r.find(" count ", at) != at + std::strlen(k) - 1) return r.substr(0, at + std::strlen(k));
            }
            return {};
        };
        for (usize i = 0; i < v.size();) {
            const std::string p = store(v[i]);
            usize j = i + 1;
            if (!p.empty())
                while (j < v.size() && store(v[j]) == p) ++j;
            std::sort(v.begin() + static_cast<long>(i), v.begin() + static_cast<long>(j));
            i = j;
        }
        return v;
    };
    // Design decision 6: Vitreo's decoders are not Direct3D aware. Windows'
    // decoder here is, so its loader marks the source and decoder nodes
    // MF_TOPONODE_D3DAWARE with the presenter under {b8aa3129-...} (source)
    // and {66289bfb-...} (decoder); a decoder that is not D3D aware leaves
    // those nodes bare (recorded == EVR software decoder session, replayed
    // by SoftwareDecoderRowsReplay). Those nodes' D3D rows are taken out
    // (and their store's count row lowered); the output node's
    // {b8aa3129-...} stays in the expectation.
    auto without_owed = [](std::vector<std::string> v) {
        static const char* kOwed[] = {" MF_TOPONODE_D3DAWARE -> ", " {b8aa3129-dfc9-423a-8acd-1d82850a3d1f} -> ",
                                      " {66289bfb-1df1-4951-a97a-d7bd1d03ac76} -> "};
        std::vector<std::string> aware;  // "<tag> full node N attrs " of the D3D-aware nodes
        for (const auto& r : v)
            if (r.find(" attrs MF_TOPONODE_D3DAWARE -> ") != std::string::npos)
                aware.push_back(r.substr(0, r.find(" attrs ") + 7));
        std::vector<std::string> out;
        for (const auto& r : v) {
            bool owed = false;
            for (const char* k : kOwed)
                for (const auto& a : aware)
                    if (r.rfind(a, 0) == 0 && r.find(k) != std::string::npos) owed = true;
            if (!owed) {
                out.push_back(r);
                continue;
            }
            const std::string count = r.substr(0, r.find(" attrs ")) + " attrs count -> 00000000 ";
            for (auto it = out.rbegin(); it != out.rend(); ++it)
                if (it->rfind(count, 0) == 0) {
                    *it = count + std::to_string(std::stoi(it->substr(count.size())) - 1);
                    break;
                }
        }
        return out;
    };
    expect_rows(normalize(without_owed(m6.section("EVR session"))), normalize(got));
}

// mf_m6_session_probe "== EVR scrub session", the default presenter's half
// (rp_scrub_body, recorded on winoracle-gpu): SetRate(0) while stopped,
// then Start(0.2 s), Start(0.5 s) and Start(current) at rate 0 each post
// MESessionStarted and, once the presenter shows the frame (EC_SCRUB_TIME),
// MESessionScrubSampleComplete; GetCurrentImage has the frame. SetRate(1)
// while scrubbing returns S_OK and posts no MESessionRateChanged, and
// Start(current) after it still scrubs (one more Started + ScrubSampleComplete,
// no MESessionEnded).
TEST_P(MfEvrSessionTest, ScrubSessionDefaultPresenterRowsReplay) {
    attach_video();
    const GuestAddr ao = out_ptr();
    ASSERT_EQ(mf_create_video_renderer_activate(mgr, marshaler, kVideoWindow, ao), S_OK_HR);
    const GuestAddr act = static_cast<GuestAddr>(rd_ptr(ao));
    std::vector<std::string> got;
    // The probe's ss_wait(..., ms) that may time out: a bounded virtual wait.
    auto posted_within = [&](Sess& s, u32 type, usize from, int steps) {
        for (int i = 0; i < steps; ++i) {
            drain(s, true);
            if (seen(s, type, from)) return true;
            step();
        }
        drain(s, true);
        return seen(s, type, from);
    };
    {
        const std::string tag = "scrub default presenter";
        got.push_back(tag + " probe window: created");
        Sess s = make_session();
        current = &s;
        RpCase c = rp_partial("v.mp4", act, 0);
        usize mk = s.types.size();
        got.push_back(fmt("%s SetTopology -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, c.topo})));
        ASSERT_TRUE(run_until(s, ms::kMESessionTopologyStatus, mk, true));
        quiet(s);
        u32 h = 0;
        const GuestAddr dc = get_service(s.cell, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, h);
        got.push_back(fmt("%s display control -> %08x", tag.c_str(), h));
        set_rate(s, tag + " stopped", 0.0f, got);
        const struct { const char* name; const char* phase; i64 at; } starts[] = {
            {"Start(0.2 s)", "scrub 0.2 s", 2000000}, {"Start(0.5 s)", "scrub 0.5 s", 5000000}, {"Start(current)", "scrub current", -1}};
        for (const auto& st : starts) {
            mk = s.types.size();
            got.push_back(fmt("%s %s at rate 0 -> %08x", tag.c_str(), st.name, st.at < 0 ? start_empty(s) : start_i8(s, st.at)));
            EXPECT_TRUE(run_until(s, ms::kMESessionStarted, mk, true)) << st.name;
            (void)posted_within(s, ms::kMESessionScrubSampleComplete, mk, 25);  // the probe's ss_settle(500)
            quiet(s);
            if (dc) image_row(tag + " " + st.phase, dc, got);
        }
        {
            u32 rh = 0;
            const GuestAddr rc = get_service(s.cell, ms::MF_RATE_CONTROL_SERVICE, ms::IID_IMFRateControl, rh);
            ASSERT_NE(rc, 0u);
            const float one = 1.0f;
            u32 bits = 0;
            std::memcpy(&bits, &one, 4);
            cpu.sse.xmm[2].u32_[0] = bits;
            mk = s.types.size();
            got.push_back(fmt("%s scrubbing SetRate(1.0) -> %08x", tag.c_str(), call_slot(rc, RcSetRate, {0, bits})));
            if (!posted_within(s, ms::kMESessionRateChanged, mk, 25))
                got.push_back(tag + " scrubbing MESessionRateChanged: not posted within 5000 ms");
            rel(rc);
        }
        mk = s.types.size();
        got.push_back(fmt("%s Start(current) at rate 1 -> %08x", tag.c_str(), start_empty(s)));
        if (!posted_within(s, ms::kMESessionEnded, mk, 75)) got.push_back(tag + " MESessionEnded: not posted within 15000 ms");
        quiet(s);
        ss_flush(s, tag, got);
        ss_close(s, tag, got);
        rel(dc);
        current = nullptr;
        rel(s.cell);
        s.obj.reset();
        rp_free(c);
    }
    rel(act);
    detach_video();
    std::vector<std::string> want;
    for (const auto& r : m6.section("EVR scrub session"))
        if (r.rfind("scrub default presenter ", 0) == 0) want.push_back(r);
    expect_rows(want, got);
}

// mf_m6_frame_step{64,32}.expected (mf_m6_session_probe "== EVRF frame
// step", rp_frame_step_body, recorded on winoracle-gpu, x86 == x64): Learn
// "How to Write an EVR Presenter", Frame Stepping, sent straight to the EVR's
// default presenter (MFGetService(session, MR_VIDEO_RENDER_SERVICE,
// IMFVideoPresenter)) because no public session call makes the EVR send it.
// Paused at 1x every STEP / CANCELSTEP is S_OK and raises no session event;
// a pending STEP(2) does not change the events of a later Start. Scrubbing
// (rate 0) STEP(1) shows a later frame and raises
// MESessionScrubSampleComplete (EC_SCRUB_TIME); with the session stopped the
// messages are S_OK and there is no image; after the session's Shutdown
// ProcessMessage is MF_E_SHUTDOWN.
TEST_P(MfEvrSessionTest, FrameStepRowsReplay) {
    attach_video();
    const GuestAddr ao = out_ptr();
    ASSERT_EQ(mf_create_video_renderer_activate(mgr, marshaler, kVideoWindow, ao), S_OK_HR);
    const GuestAddr act = static_cast<GuestAddr>(rd_ptr(ao));
    std::vector<std::string> got;
    const std::string tag = "frame step";
    // GetCurrentImage's time stamp, -7 when there is no image (rp_frame_step_body fs_ts).
    auto image_ts = [&](GuestAddr dc) -> i64 {
        const GuestAddr bih = alloc(40), dib = out_ptr(), cb = alloc(4), ts = alloc(8);
        for (u32 i = 0; i < 40; i += 4) (void)marshaler.write_u32(bih + i, 0);
        (void)marshaler.write_u32(bih, 40);
        (void)marshaler.write_ptr(dib, 0);
        (void)marshaler.write_u64(ts, static_cast<u64>(-7));
        const u32 h = call_slot(dc, DcImage, {bih, dib, cb, ts});
        // The probe's CoTaskMemFree of the DIB (the test heap is small).
        if (const u64 bits = rd_ptr(dib)) mgr.runtime().task_free(static_cast<GuestAddr>(bits));
        return h == 0 ? static_cast<i64>(rd64(ts)) : -7;
    };
    {
        got.push_back(tag + " probe window: created");
        Sess s = make_session();
        current = &s;
        RpCase c = rp_partial("v.mp4", act, 0);
        usize mk = s.types.size();
        got.push_back(fmt("%s SetTopology -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, c.topo})));
        ASSERT_TRUE(run_until(s, ms::kMESessionTopologyStatus, mk, true));
        quiet(s);
        u32 h = 0;
        const GuestAddr dc = get_service(s.cell, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, h);
        got.push_back(fmt("%s display control -> %08x", tag.c_str(), h));
        const GuestAddr p = get_service(s.cell, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoPresenter, h);
        got.push_back(fmt("%s session MR_VIDEO_RENDER_SERVICE IMFVideoPresenter -> %08x", tag.c_str(), h));
        ss_flush(s, tag + " ready", got);
        ASSERT_NE(p, 0u);
        i64 prev = -7;
        // fs_msg: ProcessMessage (IMFVideoPresenter slot 8), the probe's
        // ss_settle(ms) in 20 ms virtual steps, the events, the frame.
        auto msg = [&](u32 type, u64 param, const std::string& text, int settle_ms) {
            got.push_back(fmt("%s ProcessMessage(%s) -> %08x", tag.c_str(), text.c_str(), call_slot(p, 8, {type, param})));
            for (int i = 0; i < settle_ms / 20; ++i) {
                drain(s, true);
                step();
            }
            quiet(s);
            ss_flush(s, tag + " " + text, got);
            const i64 t = dc ? image_ts(dc) : -7;
            got.push_back(fmt("%s %s frame: %s", tag.c_str(), text.c_str(),
                              t == -7 ? "none" : (t > prev ? "later" : (t == prev ? "same" : "earlier"))));
            prev = t;
        };
        constexpr u32 kStep = 6, kCancelStep = 7;  // MFVP_MESSAGE_STEP / CANCELSTEP (evr.h)
        mk = s.types.size();
        got.push_back(fmt("%s Start -> %08x", tag.c_str(), start_empty(s)));
        // Started without moving virtual time: the probe's real-time
        // ss_settle(300) is the only playing time (v.mp4 is 0.8 s).
        ASSERT_TRUE(wait_still(s, ms::kMESessionStarted, mk));
        for (int i = 0; i < 15; ++i) step();  // ss_settle(300)
        quiet(s);
        mk = s.types.size();
        got.push_back(fmt("%s Pause -> %08x", tag.c_str(), call_slot(s.cell, SPause, {})));
        ASSERT_TRUE(wait_still(s, ms::kMESessionPaused, mk));
        quiet(s);
        ss_flush(s, tag + " paused", got);
        prev = dc ? image_ts(dc) : -7;
        got.push_back(fmt("%s paused frame: %s", tag.c_str(), prev == -7 ? "none" : "set"));
        msg(kStep, 1, "STEP(1)", 500);
        msg(kStep, 3, "STEP(3)", 500);
        msg(kCancelStep, 0, "CANCELSTEP", 300);
        msg(kCancelStep, 0, "CANCELSTEP again", 300);
        msg(kStep, 1, "STEP(1) after cancel", 500);
        msg(kStep, 0, "STEP(0)", 300);
        msg(kStep, 2, "STEP(2) then Start", 0);
        mk = s.types.size();
        got.push_back(fmt("%s Start(current) after step -> %08x", tag.c_str(), start_empty(s)));
        ASSERT_TRUE(wait_still(s, ms::kMESessionStarted, mk));
        // The probe's real-time ss_settle(300) after a Start includes the
        // start latency; Windows did not reach v.mp4's end (no
        // MEEndOfPresentation through Stop): 200 ms of playing time here.
        for (int i = 0; i < 10; ++i) step();
        quiet(s);
        ss_flush(s, tag + " resumed", got);
        if (dc) {
            const i64 t = image_ts(dc);
            got.push_back(fmt("%s resumed frame: %s", tag.c_str(), t == -7 ? "none" : (t > prev ? "later" : (t == prev ? "same" : "earlier"))));
            prev = t;
        }
        mk = s.types.size();
        got.push_back(fmt("%s Pause again -> %08x", tag.c_str(), call_slot(s.cell, SPause, {})));
        ASSERT_TRUE(wait_still(s, ms::kMESessionPaused, mk));
        set_rate(s, tag + " paused", 0.0f, got);
        mk = s.types.size();
        got.push_back(fmt("%s Start(current) at rate 0 -> %08x", tag.c_str(), start_empty(s)));
        ASSERT_TRUE(run_until(s, ms::kMESessionStarted, mk, true));
        for (int i = 0; i < 25; ++i) {
            drain(s, true);
            step();
        }
        quiet(s);
        ss_flush(s, tag + " scrubbing", got);
        prev = dc ? image_ts(dc) : -7;
        msg(kStep, 1, "scrub STEP(1)", 500);
        msg(kCancelStep, 0, "scrub CANCELSTEP", 300);
        mk = s.types.size();
        got.push_back(fmt("%s Stop -> %08x", tag.c_str(), call_slot(s.cell, SStop, {})));
        ASSERT_TRUE(run_until(s, ms::kMESessionStopped, mk, true));
        ss_flush(s, tag + " stopped", got);
        if (dc) image_row(tag + " stopped", dc, got);
        msg(kStep, 1, "stopped STEP(1)", 300);
        msg(kCancelStep, 0, "stopped CANCELSTEP", 300);
        ss_close(s, tag, got);
        got.push_back(fmt("%s ProcessMessage(STEP(1)) after session Shutdown -> %08x", tag.c_str(), call_slot(p, 8, {kStep, 1})));
        rel(p);
        rel(dc);
        current = nullptr;
        rel(s.cell);
        s.obj.reset();
        rp_free(c);
    }
    rel(act);
    // rp_frame_step_running_body: STEP(1) while playing at 1x shows the next
    // frame, then every later frame (and the end) is held; CANCELSTEP does
    // not let them go (no MESessionEnded within 15 s).
    {
        const std::string rt = "running step";
        const GuestAddr ao2 = out_ptr();
        ASSERT_EQ(mf_create_video_renderer_activate(mgr, marshaler, kVideoWindow, ao2), S_OK_HR);
        const GuestAddr act2 = static_cast<GuestAddr>(rd_ptr(ao2));
        got.push_back(rt + " probe window: created");
        Sess s = make_session();
        current = &s;
        RpCase c = rp_partial("v.mp4", act2, 0);
        usize mk = s.types.size();
        got.push_back(fmt("%s SetTopology -> %08x", rt.c_str(), call_slot(s.cell, SSetTopology, {0, c.topo})));
        ASSERT_TRUE(run_until(s, ms::kMESessionTopologyStatus, mk, true));
        quiet(s);
        u32 h = 0;
        const GuestAddr dc = get_service(s.cell, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, h);
        const GuestAddr p = get_service(s.cell, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoPresenter, h);
        got.push_back(fmt("%s presenter -> %08x", rt.c_str(), h));
        ASSERT_NE(p, 0u);
        ASSERT_NE(dc, 0u);
        mk = s.types.size();
        got.push_back(fmt("%s Start -> %08x", rt.c_str(), start_empty(s)));
        ASSERT_TRUE(wait_still(s, ms::kMESessionStarted, mk));
        for (int i = 0; i < 7; ++i) step();  // ss_settle(150)
        quiet(s);
        ss_flush(s, rt + " started", got);
        i64 prev = image_ts(dc);
        auto frame_row = [&](const std::string& what) {
            const i64 t = image_ts(dc);
            got.push_back(fmt("%s %s frame: %s", rt.c_str(), what.c_str(), t == -7 ? "none" : (t > prev ? "later" : (t == prev ? "same" : "earlier"))));
            prev = t;
        };
        auto settle = [&](int steps) {
            for (int i = 0; i < steps; ++i) {
                drain(s, true);
                step();
            }
            quiet(s);
        };
        got.push_back(fmt("%s ProcessMessage(STEP(1)) -> %08x", rt.c_str(), call_slot(p, 8, {6, 1})));
        settle(7);
        ss_flush(s, rt + " STEP(1)", got);
        frame_row("STEP(1)");
        settle(7);
        frame_row("after step");
        got.push_back(fmt("%s ProcessMessage(CANCELSTEP) -> %08x", rt.c_str(), call_slot(p, 8, {7, 0})));
        settle(7);
        ss_flush(s, rt + " CANCELSTEP", got);
        frame_row("CANCELSTEP");
        mk = s.types.size();
        bool ended = false;
        for (int i = 0; i < 750 && !ended; ++i) {  // ss_wait(..., 15000)
            drain(s, true);
            ended = seen(s, ms::kMESessionEnded, mk);
            step();
        }
        if (!ended) got.push_back(rt + " MESessionEnded: not posted within 15000 ms");
        quiet(s);
        ss_flush(s, rt + " played", got);
        ss_close(s, rt, got);
        rel(p);
        rel(dc);
        current = nullptr;
        rel(s.cell);
        s.obj.reset();
        rp_free(c);
        rel(act2);
    }
    detach_video();
    const Recording r = Recording::load("mf_m6_frame_step", is64 ? 64 : 32);
    expect_rows(r.section("EVRF frame step"), got);
}

// mf_m6_session_probe "== EVR software decoder session" (tools/oracle_probe/
// mf_m6_renderer_sections.c SwDec / sw_session_body): v.mp4 into an EVR
// activate through an explicit decoder node whose MFT is not Direct3D aware
// (a wrapper around Vitreo's H.264 decoder whose GetAttributes store lacks
// MF_SA_D3D_AWARE / MF_SA_D3D11_AWARE and whose SET_D3D_MANAGER is
// E_NOTIMPL), each distinct call text logged once per phase. A guest
// Direct3D 9 device (services.d3d9) makes the presenter's surfaces, so the
// stream sink's allocator hands the decoder surface samples. Then the
// session half of == EVR stream sink allocator (the pool the pipeline
// initialised: 0 free after resolution, 4 once stopped).
// mf_m6_session_probe "== Session attribute copy" (tools/oracle_probe/
// mf_m6_renderer_sections.c sac_run): v.mp4's video through a wrapper
// around the H.264 decoder that tags each input (TAG_IN = TAG_BOTH = its
// counter) and each output (TAG_BOTH = o<output counter>, TAG_OUT = inputs
// so far), into an IMFSampleGrabberSinkCallback2 grabber. Learn
// MFPKEY_EXATTRIBUTE_SUPPORTED; mf_transform_protocol.hpp
// copy_input_attributes.
namespace {
const MfGuid kTagIn = mf_guid(0x7c1d9a52, 0x3e4f, 0x4b80, 0xa6, 0xd1, 0x5f, 0x2e, 0x8b, 0x9c, 0x0d, 0x13);
const MfGuid kTagBoth = mf_guid(0x7c1d9a52, 0x3e4f, 0x4b80, 0xa6, 0xd1, 0x5f, 0x2e, 0x8b, 0x9c, 0x0d, 0x14);
const MfGuid kTagOut = mf_guid(0x7c1d9a52, 0x3e4f, 0x4b80, 0xa6, 0xd1, 0x5f, 0x2e, 0x8b, 0x9c, 0x0d, 0x15);
constexpr usize kTagRows = 12;
/// A grab row's TAG values ("TAG_IN=24" -> 24; o<j> as 0x80000000|j); -1: absent.
i64 tag_value(const std::string& row, const char* key) {
    const std::string k = std::string(key) + "=";
    usize at = row.find(k);
    while (at != std::string::npos && at > 0 && row[at - 1] != ',' && row[at - 1] != ' ') at = row.find(k, at + 1);
    if (at == std::string::npos) return -1;
    at += k.size();
    const bool own = row[at] == 'o';
    return (own ? 0x80000000ll : 0) + std::strtoll(row.c_str() + at + (own ? 1 : 0), nullptr, 10);
}
/// The recorded rule, checked on @p grabs (a run's grab rows in order): each
/// output keeps its own TAG_BOTH (o<j>) and TAG_OUT; it carries TAG_IN
/// exactly when an input was accepted since the previous output, and then
/// TAG_IN == TAG_OUT (the last input's attributes, once); with @p copies
/// false never.
void expect_copy_rule(const std::vector<std::string>& grabs, bool copies, const std::string& who) {
    i64 last_out = 0;
    for (usize j = 0; j < grabs.size(); ++j) {
        const std::string& r = grabs[j];
        EXPECT_EQ(tag_value(r, "TAG_BOTH"), static_cast<i64>(0x80000000ll + static_cast<i64>(j) + 1)) << who << ": " << r;
        const i64 out = tag_value(r, "TAG_OUT"), in = tag_value(r, "TAG_IN");
        EXPECT_GT(out, 0) << who << ": " << r;
        if (copies && out != last_out) EXPECT_EQ(in, out) << who << ": " << r;
        else EXPECT_EQ(in, -1) << who << ": " << r;
        last_out = out;
    }
}
}  // namespace

void MfEvrSessionTest::attribute_copy_run(const std::string& tag, int ps, std::vector<std::string>& got) {
    const auto factory = mgr.transforms().host_class(mft::CLSID_CMSH264DecoderMFT);
    ASSERT_TRUE(factory.has_value());
    const GuestAddr io = out_ptr();
    got.push_back(fmt("%s decoder ActivateObject -> %08x", tag.c_str(), (*factory)(marshaler, ms::IID_IMFTransform, io)));
    const GuestAddr inner = static_cast<GuestAddr>(rd_ptr(io));
    ASSERT_NE(inner, 0u);
    got.push_back(tag + " wrapper: " + (ps == 0 ? "no IPropertyStore" : ps == 2 ? "store TRUE" : ps == 3 ? "store FALSE" : "empty store"));
    std::mutex mu;
    std::vector<std::string> calls, ins, outs;
    u32 nin = 0, nout = 0;
    auto log = [&](const std::string& e) {
        std::lock_guard<std::mutex> lock(mu);
        if (std::find(calls.begin(), calls.end(), e) == calls.end()) calls.push_back(e);
    };
    auto set_u32 = [&](Marshaler& m, GuestAddr smp, const MfGuid& k, u32 v) {
        const GuestAddr g = mgr.runtime().task_alloc(16);
        (void)MfAttributeStore::write_guid(m, g, k);
        std::vector<u64> a{smp, g, v};
        (void)mgr.runtime().call(m, smp, 21 /* SetUINT32 */, a.data(), a.size());
        mgr.runtime().task_free(g);
    };
    const GuestAddr dec = make_fake({ms::IID_IMFTransform});
    const GuestAddr store = ps ? make_fake() : 0;
    if (store) {
        fake(store).refs = 1;
        fake(store).slots[0] = [&, dec](Marshaler& m, const u64* a, usize n) -> u32 {
            std::vector<u64> args(a, a + n);
            args[0] = dec;
            return mgr.runtime().call(m, dec, 0, args.data(), args.size());
        };
        // IPropertyStore::GetValue 5 (PSCreateMemoryPropertyStore: S_OK,
        // VT_EMPTY for a missing key; VT_BOOL 11 when set).
        fake(store).slots[5] = [&, ps](Marshaler& m, const u64* a, usize) -> u32 {
            const GuestAddr pv = static_cast<GuestAddr>(a[2]);
            for (u32 i = 0; i < (is64 ? 24u : 16u); i += 4) (void)m.write_u32(pv + i, 0);
            if (ps >= 2) {
                (void)m.write_u32(pv, 11);
                (void)m.write_u32(pv + 8, ps == 2 ? 0xFFFFu : 0u);
            }
            log(fmt("PS GetValue({456fe843-3c87-40c0-949d-1409c97dab2c},%u) 00000000 vt %u",
                    m.read_u32(static_cast<GuestAddr>(a[1]) + 16).value_or(0), ps >= 2 ? 11u : 0u));
            return S_OK_HR;
        };
    }
    {
        FakeGuestObject& f = fake(dec);
        f.slots[0] = [&, dec, store](Marshaler& m, const u64* a, usize) -> u32 {
            MfGuid iid{};
            (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), iid);
            if (iid == MfObjectTable::iid(MfIface::Unknown) || iid == ms::IID_IMFTransform) {
                ++fake(dec).refs;
                (void)m.write_ptr(static_cast<GuestAddr>(a[2]), dec);
                return S_OK_HR;
            }
            if (iid == mft::IID_IPropertyStore) {
                if (store) {
                    ++fake(store).refs;
                    (void)m.write_ptr(static_cast<GuestAddr>(a[2]), store);
                }
                log(std::string("QI IID_IPropertyStore ") + (store ? "yes" : "no"));
                if (store) return S_OK_HR;
            }
            (void)m.write_ptr(static_cast<GuestAddr>(a[2]), 0);
            return E_NOINTERFACE_HR;
        };
        auto fwd = [&, inner](Marshaler& m, u32 slot, const u64* a, usize n) -> u32 {
            std::vector<u64> args(a, a + n);
            args[0] = inner;
            return mgr.runtime().call(m, inner, slot, args.data(), args.size());
        };
        for (u32 slot = 3; slot <= 25; ++slot)
            f.slots[slot] = [fwd, slot](Marshaler& m, const u64* a, usize n) -> u32 { return fwd(m, slot, a, n); };
        f.slots[24] = [&, fwd](Marshaler& m, const u64* a, usize n) -> u32 {  // ProcessInput
            const GuestAddr smp = static_cast<GuestAddr>(a[2]);
            u32 k = 0;
            if (smp) {
                std::lock_guard<std::mutex> lock(mu);
                k = ++nin;
            }
            i64 tm = -1;
            if (smp) {
                set_u32(m, smp, kTagIn, k);
                set_u32(m, smp, kTagBoth, k);
                if (auto so = mgr.samples().find(smp)) tm = so->sample_time().value_or(-1);
            }
            const u32 h = fwd(m, 24, a, n);
            std::lock_guard<std::mutex> lock(mu);
            if (k && k <= kTagRows) ins.push_back(fmt("in %u time %lld -> %08x", k, static_cast<long long>(tm), h));
            return h;
        };
        f.slots[25] = [&, fwd](Marshaler& m, const u64* a, usize n) -> u32 {  // ProcessOutput
            const u32 h = fwd(m, 25, a, n);
            const GuestAddr odb = static_cast<GuestAddr>(a[3]);
            const GuestAddr smp = h == 0 && a[2] && odb ? static_cast<GuestAddr>(m.read_ptr(odb + (is64 ? 8 : 4)).value_or(0)) : 0;
            if (smp) {
                u32 j = 0, k = 0;
                {
                    std::lock_guard<std::mutex> lock(mu);
                    j = ++nout;
                    k = nin;
                }
                set_u32(m, smp, kTagBoth, 0x80000000u | j);
                set_u32(m, smp, kTagOut, k);
                std::lock_guard<std::mutex> lock(mu);
                if (j <= kTagRows) outs.push_back(fmt("out %u after input %u", j, k));
            }
            return h;
        };
    }
    // The grabber: each OnProcessSampleEx's attributes, TAG values only.
    auto g = make_grabber_callback(true);
    std::vector<std::string> grabs;
    g->on_sample = [&](Marshaler& m, const u64* a, usize) {
        const usize sz = is64 ? 6 : 8;
        u32 h = 0;
        const auto items = MfAttributeStore::read_any(mgr.runtime(), m, static_cast<GuestAddr>(a[sz + 1]), h);
        std::vector<std::string> keys;
        if (items)
            for (const auto& it : *items) {
                const char* name = it.key == kTagIn ? "TAG_IN" : it.key == kTagBoth ? "TAG_BOTH" : it.key == kTagOut ? "TAG_OUT" : nullptr;
                if (!name) continue;
                keys.push_back(std::string(name) + "=" +
                               (it.u32v & 0x80000000u ? "o" + std::to_string(it.u32v & 0x7fffffffu) : std::to_string(it.u32v)));
            }
        std::sort(keys.begin(), keys.end());
        std::string row;
        for (const auto& k : keys) row += (row.empty() ? "" : ",") + k;
        std::lock_guard<std::mutex> lock(mu);
        if (grabs.size() < kTagRows) grabs.push_back(row);
    };
    const GuestAddr nv12 = ptype(MFMediaType_Video, MFVideoFormat_NV12);
    const GuestAddr ao = out_ptr();
    got.push_back(fmt("%s MFCreateSampleGrabberSinkActivate -> %08x", tag.c_str(),
                      mf_create_sample_grabber_sink_activate(mgr, marshaler, nv12, g->cell, ao)));
    const GuestAddr act = static_cast<GuestAddr>(rd_ptr(ao));
    {
        Sess s = make_session();
        current = &s;
        RpCase c = rp_partial("v.mp4", act, 0);
        {
            auto t = mgr.table().find_as<MfTopologyObject>(c.topo);
            ASSERT_TRUE(t);
            const auto nodes = t->nodes();
            ASSERT_EQ(nodes.size(), 2u);
            const GuestAddr sn = mgr.table().primary_cell(*nodes[0]), on = mgr.table().primary_cell(*nodes[1]);
            const GuestAddr no = out_ptr();
            ASSERT_EQ(mf_create_topology_node(mgr, marshaler, 2 /* MF_TOPOLOGY_TRANSFORM_NODE */, no), S_OK_HR);
            const GuestAddr xn = static_cast<GuestAddr>(rd_ptr(no));
            ASSERT_EQ(call_slot(xn, NSetObject, {dec}), 0u);
            ASSERT_EQ(call_slot(c.topo, TAddNode, {xn}), 0u);
            ASSERT_EQ(call_slot(sn, NConnect, {0, xn, 0}), 0u);
            ASSERT_EQ(call_slot(xn, NConnect, {0, on, 0}), 0u);
            rel(xn);
        }
        usize mk = s.types.size();
        got.push_back(fmt("%s SetTopology -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, c.topo})));
        ASSERT_TRUE(run_until(s, ms::kMESessionTopologyStatus, mk, true));
        mk = s.types.size();
        got.push_back(fmt("%s Start -> %08x", tag.c_str(), start_empty(s)));
        // The probe's 1.5 s plays all of v.mp4 (recorded MESessionEnded before Stop).
        ASSERT_TRUE(run_until(s, ms::kMESessionEnded, mk, true));
        mk = s.types.size();
        got.push_back(fmt("%s Stop -> %08x", tag.c_str(), call_slot(s.cell, SStop, {})));
        ASSERT_TRUE(run_until(s, ms::kMESessionStopped, mk, true));
        ss_close(s, tag, got);
        current = nullptr;
        rel(s.cell);
        s.obj.reset();
        rp_free(c);
    }
    for (const auto& e : calls) got.push_back(tag + " wrapper call: " + e);
    for (const auto& e : ins) got.push_back(tag + " " + e);
    for (const auto& e : outs) got.push_back(tag + " " + e);
    for (usize j = 0; j < grabs.size(); ++j) got.push_back(fmt("%s grab %zu %s", tag.c_str(), j + 1, grabs[j].c_str()));
    rel(act);
    rel(nv12);
    rel(dec);
    rel(inner);
}

TEST_P(MfEvrSessionTest, AttributeCopyRowsReplay) {
    const auto recorded = m6.section("Session attribute copy");
    ASSERT_FALSE(recorded.empty());
    const std::pair<const char*, int> runs[] = {{"sac refuse", 0}, {"sac empty", 1}, {"sac true", 2}, {"sac false", 3}};
    for (const auto& [tag, ps] : runs) {
        const std::string t = tag;
        std::vector<std::string> got;
        attribute_copy_run(t, ps, got);
        // The session rows (calls, events) and the probe's input rows (the
        // source's sample times), row for row; the wrapper's interface rows
        // (QI IPropertyStore, GetValue) as a set. Each run's grab rows follow
        // the recorded rule. EXCUSED: the wrapper's other call rows, the
        // "first input attrs" row, the output rows and the grabs' other keys
        // (what Windows' H.264 decoder puts on its own samples and how many
        // inputs it buffers before its first output: 24 there, fewer in
        // Vitreo's; == EVR software decoder session excuses the same).
        auto pick = [&](const std::vector<std::string>& v, bool want) {
            std::vector<std::string> rows, iface, grabs;
            for (const auto& r : v) {
                if (r.rfind(t + " ", 0) != 0) continue;
                const std::string rest = r.substr(t.size() + 1);
                if (rest.rfind("grab ", 0) == 0) {
                    grabs.push_back(rest);
                    continue;
                }
                if (rest.rfind("wrapper call: ", 0) == 0) {
                    const std::string c = rest.substr(14);
                    if (c.rfind("QI IID_IPropertyStore", 0) == 0 || c.rfind("PS GetValue", 0) == 0) iface.push_back(c);
                    continue;
                }
                if (rest.rfind("first input attrs", 0) == 0 || rest.rfind("out ", 0) == 0) continue;
                if (rest.rfind("decoder SetUINT32", 0) == 0) continue;
                rows.push_back(r);
            }
            std::sort(iface.begin(), iface.end());
            (void)want;
            return std::make_tuple(rows, iface, grabs);
        };
        const auto [want_rows, want_iface, want_grabs] = pick(recorded, true);
        const auto [got_rows, got_iface, got_grabs] = pick(got, false);
        // The recording obeys the rule the engine implements.
        ASSERT_EQ(want_grabs.size(), kTagRows) << t;
        expect_copy_rule(want_grabs, ps != 2, t + " recorded");
        expect_rows(want_rows, got_rows);
        EXPECT_EQ(want_iface, got_iface) << t;
        EXPECT_EQ(got_grabs.size(), kTagRows) << t;
        expect_copy_rule(got_grabs, ps != 2, t);
    }
    // "sac lowlat" (MF_LOW_LATENCY on Windows' decoder: 13 inputs before its
    // first output) obeys the same rule; Vitreo's decoder is not run that way.
    std::vector<std::string> lowlat;
    for (const auto& r : recorded)
        if (r.rfind("sac lowlat grab ", 0) == 0) lowlat.push_back(r.substr(11));
    EXPECT_EQ(lowlat.size(), kTagRows);
    expect_copy_rule(lowlat, true, "sac lowlat recorded");
}

TEST_P(MfEvrSessionTest, SoftwareDecoderRowsReplay) { sw_session_replay("sw session", 0, "EVR software decoder session"); }
// The wrapper answers IPersist (a class id), IMFQualityAdvise, IPropertyStore
// and IMFGetService (mf_transform_protocol.hpp: the success paths).
TEST_P(MfEvrSessionTest, AnsweringDecoderRowsReplay) {
    sw_session_replay("swa session", kSwdAnswer, "EVR answering decoder session");
}
// The wrapper reports MF_SA_D3D_AWARE / MF_SA_D3D11_AWARE: no
// MFT_MESSAGE_SET_D3D_MANAGER reaches an application transform.
TEST_P(MfEvrSessionTest, D3DAwareDecoderRowsReplay) {
    sw_session_replay("swd session", kSwdD3D, "EVR D3D aware decoder session");
}
// Pass 22 item 4: the interfaces the pass-21 runs left unrecorded.
TEST_P(MfEvrSessionTest, MoreAnswersDecoderRowsReplay) {
    sw_session_replay("swm session", kSwdMore, "EVR unrecorded answers decoder session");
}
TEST_P(MfEvrSessionTest, PropertyBagDecoderRowsReplay) {
    sw_session_replay("swb session", kSwdBag, "EVR unrecorded property bag decoder session");
}
TEST_P(MfEvrSessionTest, ClockDecoderRowsReplay) {
    sw_session_replay("swk session", kSwdMore | kSwdClockOk, "EVR unrecorded clock decoder session");
}
TEST_P(MfEvrSessionTest, ProcessorControlDecoderRowsReplay) {
    sw_session_replay("swv session", kSwdVpc, "EVR unrecorded processor control decoder session");
}
// Pass 23 items 1 and 2: the NotifyQualityEvent values, and session rate
// changes reaching the transform's IMFRateControl.
TEST_P(MfEvrSessionTest, QualityValuesDecoderRowsReplay) {
    sw_session_replay("swq session", kSwdMore | kSwdQval, "EVR quality values decoder session");
}

// mf_m6_session_probe "== EVR slow decoder session" (SWD_SLOW: 80 ms per
// picture, v.mp4's frames are 33 ms; recorded on winoracle-gpu): the EVR
// runs seconds late ("qval ... lag value 8090974") and Windows' session
// still never degrades the application transform: no SetDropMode, no
// SetQualityLevel, only the GetQualityLevel / GetDropMode of the resolve
// and the start, as in "swq session". Replayed with the virtual clock moved
// 80 ms in each ProcessOutput.
// mf_m6_session_probe "== EVR activate answering decoder session" (SWD_ACT,
// recorded on winoracle-gpu): an application transform that also answers
// IMFActivate has MF_ACTIVATE_MFT_LOCKED read (not found) and set to 1 at
// resolution through it; nothing else changes.
TEST_P(MfEvrSessionTest, ActivateAnsweringDecoderRowsReplay) {
    sw_session_replay("swt session", kSwdMore | kSwdAct, "EVR activate answering decoder session");
}

// mf_m6_session_probe "== EVR activate locked 1 / 0 decoder session"
// (SWD_LOCK1 / SWD_LOCK0, recorded on winoracle-gpu): MF_ACTIVATE_MFT_LOCKED
// already 1 is read and left; already 0 is read and set to 1
// (mftproto::lock_activate).
TEST_P(MfEvrSessionTest, ActivateLockedDecoderRowsReplay) {
    sw_session_replay("swl1 session", kSwdMore | kSwdAct | kSwdLock1, "EVR activate locked 1 decoder session");
}
TEST_P(MfEvrSessionTest, ActivateUnlockedDecoderRowsReplay) {
    sw_session_replay("swl0 session", kSwdMore | kSwdAct | kSwdLock0, "EVR activate locked 0 decoder session");
}

TEST_P(MfEvrSessionTest, SlowDecoderRowsReplay) {
    for (const auto& r : m6.section("EVR slow decoder session")) {
        EXPECT_EQ(r.find("SetDropMode("), std::string::npos) << r;
        EXPECT_EQ(r.find("SetQualityLevel("), std::string::npos) << r;
    }
    sw_session_replay("sws session", kSwdMore | kSwdQval | kSwdSlow, "EVR slow decoder session");
}

void MfEvrSessionTest::sw_session_replay(const std::string& tag, int mode, const char* section) {
    attach_video();
    if (mode & kSwdQval) refresh_hz = 240;  // recorded "swq session ready monitor Hz: 240"
    // ---- the guest Direct3D 9 device: offscreen surfaces over guest memory.
    struct Surf { u32 w, h, format; i32 pitch; GuestAddr bits; };
    std::map<GuestAddr, Surf> surfs;
    std::mutex surf_mu;
    auto make_surface = [&](u32 w, u32 h, u32 format) {
        const GuestAddr sf = make_fake({kIID_IDirect3DSurface9});
        const i32 pitch = static_cast<i32>((w * 4 + 15) & ~15u);
        const usize bytes = static_cast<usize>(pitch) * h * 2;
        {
            std::lock_guard<std::mutex> lock(surf_mu);
            surfs[sf] = Surf{w, h, format, pitch, alloc(bytes)};
        }
        fake(sf).refs = 1;
        fake(sf).slots[12] = [&, sf](Marshaler& m, const u64* a, usize) -> u32 {  // GetDesc
            std::lock_guard<std::mutex> lock(surf_mu);
            const Surf& d = surfs.at(sf);
            const u32 v[8] = {d.format, 1, 0, 0, 0, 0, d.w, d.h};
            for (u32 i = 0; i < 8; ++i) (void)m.write_u32(static_cast<GuestAddr>(a[1]) + 4 * i, v[i]);
            return S_OK_HR;
        };
        fake(sf).slots[13] = [&, sf](Marshaler& m, const u64* a, usize) -> u32 {  // LockRect
            std::lock_guard<std::mutex> lock(surf_mu);
            const Surf& d = surfs.at(sf);
            (void)m.write_u32(static_cast<GuestAddr>(a[1]), static_cast<u32>(d.pitch));
            (void)m.write_ptr(static_cast<GuestAddr>(a[1]) + (is64 ? 8 : 4), d.bits);
            return S_OK_HR;
        };
        fake(sf).slots[14] = [](Marshaler&, const u64*, usize) -> u32 { return S_OK_HR; };  // UnlockRect
        return sf;
    };
    mgr.runtime().services.d3d9.create_device = [&](Marshaler&, GuestAddr& dev) -> u32 {
        dev = make_fake({kIID_IDirect3DDevice9});
        fake(dev).refs = 1;
        fake(dev).slots[36] = [&](Marshaler& m, const u64* a, usize) -> u32 {  // CreateOffscreenPlainSurface
            const GuestAddr sf = make_surface(static_cast<u32>(a[1]), static_cast<u32>(a[2]), static_cast<u32>(a[3]));
            return m.write_ptr(static_cast<GuestAddr>(a[5]), sf).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        return S_OK_HR;
    };
    // ---- SwDec: the wrapper MFT.
    std::mutex log_mu;
    std::vector<std::string> seen;
    std::vector<i64> latencies, lags;  ///< NotifyQualityEvent values, guarded by log_mu
    auto log = [&](const std::string& e) {
        std::lock_guard<std::mutex> lock(log_mu);
        if (std::find(seen.begin(), seen.end(), e) == seen.end() && seen.size() < 96) seen.push_back(e);
    };
    auto iid_name = [&](const MfGuid& g) -> std::string {
        const std::pair<MfGuid, const char*> names[] = {
            {mft::IID_IMFActivate, "IID_IMFActivate"}, {mft::IID_IPropertyStore, "IID_IPropertyStore"},
            {ms::IID_IMFGetService, "IID_IMFGetService"}, {mft::IID_IMFQualityAdvise2, "IID_IMFQualityAdvise2"},
            {ms::IID_IMFQualityAdvise, "IID_IMFQualityAdvise"},
            {mfsrc::kIidIMFVideoProcessorControl, "IID_IMFVideoProcessorControl"},
            {ms::IID_IMFAttributes, "IID_IMFAttributes"}, {ms::IID_IMFTransform, "IID_IMFTransform"},
            {ms::MF_RATE_CONTROL_SERVICE, "MF_RATE_CONTROL_SERVICE"}, {ms::IID_IMFRateSupport, "IID_IMFRateSupport"},
            {ms::IID_IMFRateControl, "IID_IMFRateControl"}, {ms::IID_IMFClock, "IID_IMFClock"},
            {ms::MR_VIDEO_RENDER_SERVICE, "MR_VIDEO_RENDER_SERVICE"},
            {ms::IID_IMFVideoDisplayControl, "IID_IMFVideoDisplayControl"},
        };
        for (const auto& [k, n] : names)
            if (k == g) return n;
        return guid_text(g);
    };
    auto message_name = [](u32 v) -> std::string {
        const std::pair<u32, const char*> names[] = {
            {kMftMessageCommandFlush, "MFT_MESSAGE_COMMAND_FLUSH"},
            {kMftMessageCommandDrain, "MFT_MESSAGE_COMMAND_DRAIN"},
            {kMftMessageSetD3DManager, "MFT_MESSAGE_SET_D3D_MANAGER"},
            {kMftMessageDropSamples, "MFT_MESSAGE_DROP_SAMPLES"},
            {kMftMessageCommandTick, "MFT_MESSAGE_COMMAND_TICK"},
            {kMftMessageNotifyBeginStreaming, "MFT_MESSAGE_NOTIFY_BEGIN_STREAMING"},
            {kMftMessageNotifyEndStreaming, "MFT_MESSAGE_NOTIFY_END_STREAMING"},
            {kMftMessageNotifyEndOfStream, "MFT_MESSAGE_NOTIFY_END_OF_STREAM"},
            {kMftMessageNotifyStartOfStream, "MFT_MESSAGE_NOTIFY_START_OF_STREAM"},
            {kMftMessageNotifyReleaseResources, "MFT_MESSAGE_NOTIFY_RELEASE_RESOURCES"},
            {kMftMessageNotifyReacquireResources, "MFT_MESSAGE_NOTIFY_REACQUIRE_RESOURCES"},
            {kMftMessageNotifyEvent, "MFT_MESSAGE_NOTIFY_EVENT"},
            {kMftMessageCommandSetOutputStreamState, "MFT_MESSAGE_COMMAND_SET_OUTPUT_STREAM_STATE"},
            {kMftMessageCommandFlushOutputStream, "MFT_MESSAGE_COMMAND_FLUSH_OUTPUT_STREAM"},
            {kMftMessageCommandMarker, "MFT_MESSAGE_COMMAND_MARKER"},
        };
        for (const auto& [k, n] : names)
            if (k == v) return n;
        return fmt("%u", v);
    };
    auto sub_name = [&](GuestAddr t) -> std::string {
        if (!t) return "NULL";
        u32 h = 0;
        auto items = MfAttributeStore::read_any(mgr.runtime(), marshaler, t, h);
        if (!items) return "?";
        return gname(mfconv::get_guid(*items, MF_MT_SUBTYPE).value_or(MfGuid{}));
    };
    auto sample_kind = [&](GuestAddr smp) -> std::string {
        if (!smp) return "none";
        const GuestAddr bo = out_ptr();
        (void)marshaler.write_ptr(bo, 0);
        if (call_slot(smp, 40, {0, bo}) != 0 || !rd_ptr(bo)) return "no buffer";
        const GuestAddr b = static_cast<GuestAddr>(rd_ptr(bo));
        std::string kind = "memory";
        u32 h = 0;
        if (const GuestAddr sf = get_service(b, ms::MR_BUFFER_SERVICE, kIID_IDirect3DSurface9, h)) {
            kind = "D3D9 surface";
            rel(sf);
        }
        if (kind == "memory")
            if (const GuestAddr b2 = rqi(b, mfdxgi::kIidIMF2DBuffer)) {
                kind = "2D";
                rel(b2);
            }
        rel(b);
        return kind;
    };
    const auto factory = mgr.transforms().host_class(mft::CLSID_CMSH264DecoderMFT);
    ASSERT_TRUE(factory.has_value());
    const GuestAddr io = out_ptr();
    std::vector<std::string> got;
    got.push_back(tag + " probe window: created");
    got.push_back(fmt("%s decoder ActivateObject -> %08x", tag.c_str(), (*factory)(marshaler, ms::IID_IMFTransform, io)));
    const GuestAddr inner = static_cast<GuestAddr>(rd_ptr(io));
    ASSERT_NE(inner, 0u);
    // The wrapper's attribute store: the decoder's without the D3D keys.
    GuestAddr wattrs = 0;
    {
        const GuestAddr ao = out_ptr();
        ASSERT_EQ(mgr.create_object(marshaler, MfIface::Attributes, ao), S_OK_HR);
        wattrs = static_cast<GuestAddr>(rd_ptr(ao));
        const GuestAddr ia = out_call(inner, 8 /* GetAttributes */, {});
        if (ia) {
            u32 h = 0;
            if (auto items = MfAttributeStore::read_any(mgr.runtime(), marshaler, ia, h)) {
                std::vector<Item> keep;
                for (const auto& it : *items)
                    if (it.key != mft::MF_SA_D3D_AWARE && it.key != mft::MF_SA_D3D11_AWARE) keep.push_back(it);
                if (mode & kSwdD3D)
                    // Windows' decoder reports both (recorded "swd session
                    // wrapper mode: refuses d3d d3d9 1 d3d11 1"); Vitreo's
                    // is not aware (design decision 6), so the wrapper says so.
                    for (const MfGuid& k : {mft::MF_SA_D3D_AWARE, mft::MF_SA_D3D11_AWARE}) {
                        Item it;
                        it.key = k;
                        it.vt = kVtUi4;
                        it.u32v = 1;
                        keep.push_back(it);
                    }
                mgr.table().find_as<MfAttributeObject>(wattrs)->attrs.assign(marshaler, keep);
            }
            rel(ia);
        }
    }
    const GuestAddr dec = make_fake({ms::IID_IMFTransform});
    // SWD_ANSWER's interfaces (swd_qi): their QueryInterface is the
    // wrapper's, each call logged as the probe logs it.
    std::vector<std::pair<MfGuid, GuestAddr>> answers;
    if (mode & kSwdAnswer) {
        const MfGuid kClsid = mf_guid(0x5a4e1f3c, 0x8d2b, 0x4c61, 0x9b, 0x7e, 0x2f, 0x0d, 0x6a, 0x1c, 0x3e, 0x58);
        const GuestAddr pe = make_fake(), qa = make_fake(), ps = make_fake(), gs = make_fake();
        answers = {{mftproto::IID_IPersist, pe}, {ms::IID_IMFQualityAdvise, qa}, {mft::IID_IPropertyStore, ps},
                   {ms::IID_IMFGetService, gs}};
        for (auto& [iid, o] : answers) {
            fake(o).refs = 1;
            fake(o).slots[0] = [&, dec](Marshaler& m, const u64* a, usize n) -> u32 {
                std::vector<u64> args(a, a + n);
                args[0] = dec;
                return mgr.runtime().call(m, dec, 0, args.data(), args.size());
            };
        }
        fake(pe).slots[3] = [&, kClsid](Marshaler& m, const u64* a, usize) -> u32 {
            log("IPersist GetClassID");
            if (!a[1]) return E_POINTER_HR;
            return MfAttributeStore::write_guid(m, static_cast<GuestAddr>(a[1]), kClsid) ? S_OK_HR : E_POINTER_HR;
        };
        // IMFQualityAdvise GetDropMode 5 / GetQualityLevel 6 (MF_DROP_MODE_NONE, MF_QUALITY_NORMAL).
        fake(qa).slots[5] = [&](Marshaler& m, const u64* a, usize) -> u32 {
            log(std::string("QA GetDropMode") + (a[1] ? "" : " NULL"));
            return a[1] && m.write_u32(static_cast<GuestAddr>(a[1]), 0).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        fake(qa).slots[6] = [&](Marshaler& m, const u64* a, usize) -> u32 {
            log(std::string("QA GetQualityLevel") + (a[1] ? "" : " NULL"));
            return a[1] && m.write_u32(static_cast<GuestAddr>(a[1]), 0).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        // IPropertyStore::GetValue 5 over an empty memory store: S_OK, VT_EMPTY
        // (PSCreateMemoryPropertyStore, recorded "vt 0").
        fake(ps).slots[5] = [&](Marshaler& m, const u64* a, usize) -> u32 {
            MfGuid fmtid{};
            (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), fmtid);
            const u32 pid = m.read_u32(static_cast<GuestAddr>(a[1]) + 16).value_or(0);
            for (u32 i = 0; i < (is64 ? 24u : 16u); i += 4) (void)m.write_u32(static_cast<GuestAddr>(a[2]) + i, 0);
            log(fmt("PS GetValue(%s,%u) 00000000 vt 0", iid_name(fmtid).c_str(), pid));
            return S_OK_HR;
        };
        fake(gs).slots[3] = [&](Marshaler& m, const u64* a, usize) -> u32 {
            MfGuid svc{}, iid{};
            (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), svc);
            (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[2]), iid);
            if (a[3]) (void)m.write_ptr(static_cast<GuestAddr>(a[3]), 0);
            log("GS GetService(" + iid_name(svc) + "," + iid_name(iid) + ") c00d36ba");
            return a[3] ? ms::kMF_E_UNSUPPORTED_SERVICE : E_POINTER_HR;
        };
    }
    // SWD_MORE / SWD_BAG / SWD_VPC (swd_qi's second table): IPersistStorage,
    // IPersistPropertyBag, IMFQualityAdvise2 (also for IMFQualityAdvise),
    // IPropertyStore, IMFGetService answering IMFRateControl and IMFClock,
    // IMFVideoProcessorControl; every call logged as the probe logs it.
    if (mode & (kSwdMore | kSwdBag | kSwdVpc)) {
        auto unk = [&, dec](GuestAddr o) {
            fake(o).refs = 1;
            fake(o).slots[0] = [&, dec](Marshaler& m, const u64* a, usize n) -> u32 {
                std::vector<u64> args(a, a + n);
                args[0] = dec;
                return mgr.runtime().call(m, dec, 0, args.data(), args.size());
            };
        };
        const MfGuid kClsid = mf_guid(0x5a4e1f3c, 0x8d2b, 0x4c61, 0x9b, 0x7e, 0x2f, 0x0d, 0x6a, 0x1c, 0x3e, 0x58);
        auto class_id = [&, kClsid](const char* who) {
            return [&, kClsid, who](Marshaler& m, const u64* a, usize) -> u32 {
                log(std::string(who) + " GetClassID");
                if (!a[1]) return E_POINTER_HR;
                return MfAttributeStore::write_guid(m, static_cast<GuestAddr>(a[1]), kClsid) ? S_OK_HR : E_POINTER_HR;
            };
        };
        const GuestAddr pbg = make_fake();
        unk(pbg);
        fake(pbg).slots[3] = class_id("IPersistPropertyBag");
        if (mode & kSwdBag) answers.push_back({mftproto::IID_IPersistPropertyBag, pbg});
        if (mode & kSwdVpc) {
            const GuestAddr vpc = make_fake();
            unk(vpc);
            const char* names[] = {"SetBorderColor", "SetSourceRectangle", "SetDestinationRectangle", "SetMirror",
                                   "SetRotation", "SetConstrictionSize"};
            for (u32 i = 0; i < 6; ++i)
                fake(vpc).slots[3 + i] = [&, n = std::string(names[i])](Marshaler&, const u64*, usize) -> u32 {
                    log("VPC " + n);
                    return S_OK_HR;
                };
            answers.push_back({mfsrc::kIidIMFVideoProcessorControl, vpc});
        }
        if (mode & kSwdMore) {
            const GuestAddr pst = make_fake(), qa2 = make_fake(), ps = make_fake(), gs = make_fake(), rc = make_fake(),
                            ck = make_fake();
            for (GuestAddr o : {pst, qa2, ps, gs, rc, ck}) unk(o);
            fake(pst).slots[3] = class_id("IPersistStorage");
            fake(qa2).slots[5] = [&](Marshaler& m, const u64* a, usize) -> u32 {
                log(std::string("QA GetDropMode") + (a[1] ? "" : " NULL"));
                return a[1] && m.write_u32(static_cast<GuestAddr>(a[1]), 0).is_ok() ? S_OK_HR : E_POINTER_HR;
            };
            fake(qa2).slots[6] = [&](Marshaler& m, const u64* a, usize) -> u32 {
                log(std::string("QA GetQualityLevel") + (a[1] ? "" : " NULL"));
                return a[1] && m.write_u32(static_cast<GuestAddr>(a[1]), 0).is_ok() ? S_OK_HR : E_POINTER_HR;
            };
            fake(qa2).slots[8] = [&](Marshaler& m, const u64* a, usize) -> u32 {  // NotifyQualityEvent
                // As swdqa2_notify logs it; the values are kept for the
                // latency / lag checks (the recorded ones are timing).
                const auto ev = mgr.table().find_as<MfMediaEventObject>(static_cast<GuestAddr>(a[1]));
                if (ev) {
                    const auto keys = ev->attrs.count();
                    const MfAttributeStore::Item& v = ev->value();
                    i64 x = 0;
                    std::memcpy(&x, v.raw.data(), sizeof x);
                    log(fmt("QA2 NotifyQualityEvent(%s)%s status %08x ext %s vt %u attrs %s",
                            ev->type() == ms::kMEQualityNotify ? "MEQualityNotify" : "other", a[2] ? "" : " NULL flags",
                            ev->status(), guid_text(ev->ext_type()).c_str(), static_cast<u32>(v.vt),
                            keys ? "some" : "none"));
                    std::lock_guard<std::mutex> lock(log_mu);
                    if (ev->ext_type() == mfsession::MF_QUALITY_NOTIFY_PROCESSING_LATENCY) latencies.push_back(x);
                    else if (ev->ext_type() == mfsession::MF_QUALITY_NOTIFY_SAMPLE_LAG) lags.push_back(x);
                } else {
                    log("QA2 NotifyQualityEvent(NULL)");
                }
                if (!a[2]) return E_POINTER_HR;
                return m.write_u32(static_cast<GuestAddr>(a[2]), 0).is_ok() ? S_OK_HR : E_POINTER_HR;
            };
            fake(ps).slots[5] = [&](Marshaler& m, const u64* a, usize) -> u32 {
                MfGuid fmtid{};
                (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), fmtid);
                const u32 pid = m.read_u32(static_cast<GuestAddr>(a[1]) + 16).value_or(0);
                for (u32 i = 0; i < (is64 ? 24u : 16u); i += 4) (void)m.write_u32(static_cast<GuestAddr>(a[2]) + i, 0);
                log(fmt("PS GetValue(%s,%u) 00000000 vt 0", iid_name(fmtid).c_str(), pid));
                return S_OK_HR;
            };
            fake(rc).slots[3] = [&](Marshaler&, const u64* a, usize) -> u32 {
                float r = 0;
                const u32 bits = static_cast<u32>(a[2]);
                std::memcpy(&r, &bits, 4);
                log(fmt("RC SetRate(%d,%g)", static_cast<int>(a[1]), static_cast<double>(r)));
                return S_OK_HR;
            };
            fake(rc).slots[4] = [&](Marshaler& m, const u64* a, usize) -> u32 {
                log("RC GetRate");
                if (a[1]) (void)m.write_u32(static_cast<GuestAddr>(a[1]), 0);
                const float one = 1.0f;
                u32 b = 0;
                std::memcpy(&b, &one, 4);
                if (a[2]) (void)m.write_u32(static_cast<GuestAddr>(a[2]), b);
                return S_OK_HR;
            };
            // IMFClock: GetClockCharacteristics 3, GetCorrelatedTime 4,
            // GetContinuityKey 5, GetState 6, GetProperties 7.
            const bool ok = (mode & kSwdClockOk) != 0;
            fake(ck).slots[3] = [&, ok](Marshaler& m, const u64* a, usize) -> u32 {
                log("CK GetClockCharacteristics");
                if (!ok) return E_NOTIMPL_HR;
                return a[1] && m.write_u32(static_cast<GuestAddr>(a[1]), 2 /* FREQUENCY_10MHZ */).is_ok() ? S_OK_HR : E_POINTER_HR;
            };
            fake(ck).slots[4] = [&, ok](Marshaler& m, const u64* a, usize) -> u32 {
                log(fmt("CK GetCorrelatedTime(%u)%s%s", static_cast<u32>(a[1]), a[2] ? "" : " NULL time", a[3] ? "" : " NULL system"));
                if (!ok) return E_NOTIMPL_HR;
                if (!a[2] || !a[3]) return E_POINTER_HR;
                (void)m.write_u64(static_cast<GuestAddr>(a[2]), static_cast<u64>(now));
                (void)m.write_u64(static_cast<GuestAddr>(a[3]), static_cast<u64>(now));
                return S_OK_HR;
            };
            fake(ck).slots[5] = [&, ok](Marshaler& m, const u64* a, usize) -> u32 {
                log("CK GetContinuityKey");
                if (!ok) return E_NOTIMPL_HR;
                return a[1] && m.write_u32(static_cast<GuestAddr>(a[1]), 0).is_ok() ? S_OK_HR : E_POINTER_HR;
            };
            fake(ck).slots[6] = [&, ok](Marshaler& m, const u64* a, usize) -> u32 {
                log(fmt("CK GetState(%u)", static_cast<u32>(a[1])));
                if (!ok) return E_NOTIMPL_HR;
                return a[2] && m.write_u32(static_cast<GuestAddr>(a[2]), 1 /* MFCLOCK_STATE_RUNNING */).is_ok() ? S_OK_HR : E_POINTER_HR;
            };
            fake(ck).slots[7] = [&](Marshaler&, const u64*, usize) -> u32 {
                log("CK GetProperties");
                return E_NOTIMPL_HR;
            };
            fake(gs).slots[3] = [&, rc, ck](Marshaler& m, const u64* a, usize) -> u32 {
                MfGuid svc{}, iid{};
                (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), svc);
                (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[2]), iid);
                GuestAddr o = 0;
                if (svc == ms::MF_RATE_CONTROL_SERVICE && iid == ms::IID_IMFRateControl) o = rc;
                else if (svc == ms::IID_IMFClock && iid == ms::IID_IMFClock) o = ck;
                if (o && a[3]) {
                    ++fake(o).refs;
                    (void)m.write_ptr(static_cast<GuestAddr>(a[3]), o);
                    log("GS GetService(" + iid_name(svc) + "," + iid_name(iid) + ") 00000000");
                    return S_OK_HR;
                }
                if (a[3]) (void)m.write_ptr(static_cast<GuestAddr>(a[3]), 0);
                log("GS GetService(" + iid_name(svc) + "," + iid_name(iid) + ") c00d36ba");
                return a[3] ? ms::kMF_E_UNSUPPORTED_SERVICE : E_POINTER_HR;
            };
            answers.push_back({mftproto::IID_IPersistPropertyBag, pbg});
            answers.push_back({mftproto::IID_IPersistStorage, pst});
            answers.push_back({ms::IID_IMFQualityAdvise, qa2});
            answers.push_back({mft::IID_IMFQualityAdvise2, qa2});
            answers.push_back({mft::IID_IPropertyStore, ps});
            answers.push_back({ms::IID_IMFGetService, gs});
            answers.push_back({mfsrc::kIidIMFVideoProcessorControl, make_fake()});
            unk(answers.back().second);
        }
        if (mode & kSwdAct) {
            // SWD_ACT: IMFActivate (and its base IMFAttributes) over the
            // transform's own store; the calls the probe logs.
            const GuestAddr act = make_fake();
            unk(act);
            fake(act).slots[7] = [&, wattrs](Marshaler& m, const u64* a, usize) -> u32 {  // GetUINT32
                MfGuid k{};
                (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), k);
                const auto v = mgr.table().find_as<MfAttributeObject>(wattrs)->attrs.get_u32(k);
                const u32 h = v ? S_OK_HR : 0xC00D36E6u;  // MF_E_ATTRIBUTENOTFOUND
                if (v && a[2]) (void)m.write_u32(static_cast<GuestAddr>(a[2]), *v);
                log(fmt("ACT GetUINT32(%s) %08x", iid_name(k).c_str(), h));
                return h;
            };
            fake(act).slots[21] = [&, wattrs](Marshaler& m, const u64* a, usize) -> u32 {  // SetUINT32
                MfGuid k{};
                (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), k);
                mgr.table().find_as<MfAttributeObject>(wattrs)->attrs.set_u32(m, k, static_cast<u32>(a[2]));
                log(fmt("ACT SetUINT32(%s) 00000000", iid_name(k).c_str()));
                return S_OK_HR;
            };
            answers.push_back({ms::IID_IMFActivate, act});
            answers.push_back({ms::IID_IMFAttributes, act});
        }
    }
    {
        FakeGuestObject& f = fake(dec);
        f.slots[0] = [&, dec](Marshaler& m, const u64* a, usize) -> u32 {
            MfGuid iid{};
            (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), iid);
            if (iid == MfObjectTable::iid(MfIface::Unknown) || iid == ms::IID_IMFTransform) {
                ++fake(dec).refs;
                (void)m.write_ptr(static_cast<GuestAddr>(a[2]), dec);
                return S_OK_HR;
            }
            for (const auto& [k, o] : answers)
                if (k == iid) {
                    ++fake(o).refs;
                    (void)m.write_ptr(static_cast<GuestAddr>(a[2]), o);
                    log("QI " + iid_name(iid) + " yes");
                    return S_OK_HR;
                }
            (void)m.write_ptr(static_cast<GuestAddr>(a[2]), 0);
            log("QI " + iid_name(iid) + " no");
            return E_NOINTERFACE_HR;
        };
        auto fwd = [&, inner](Marshaler& m, u32 slot, const u64* a, usize n) -> u32 {
            std::vector<u64> args(a, a + n);
            args[0] = inner;
            return mgr.runtime().call(m, inner, slot, args.data(), args.size());
        };
        for (u32 slot = 3; slot <= 25; ++slot)
            f.slots[slot] = [fwd, slot](Marshaler& m, const u64* a, usize n) -> u32 { return fwd(m, slot, a, n); };
        f.slots[7] = [&, fwd](Marshaler& m, const u64* a, usize n) -> u32 {  // GetOutputStreamInfo
            const u32 h = fwd(m, 7, a, n);
            const u32 fl = h == 0 && a[2] ? m.read_u32(static_cast<GuestAddr>(a[2])).value_or(0) : 0;
            log(fmt("GetOutputStreamInfo(%u) %08x flags 0x%x", static_cast<u32>(a[1]), h, fl));
            return h;
        };
        f.slots[8] = [&, wattrs](Marshaler& m, const u64* a, usize) -> u32 {  // GetAttributes
            log("GetAttributes");
            if (!a[1]) return E_POINTER_HR;
            mgr.runtime().add_ref(m, wattrs);
            return m.write_ptr(static_cast<GuestAddr>(a[1]), wattrs).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[10] = [&, fwd](Marshaler& m, const u64* a, usize n) -> u32 {  // GetOutputStreamAttributes
            const u32 h = fwd(m, 10, a, n);
            log(fmt("GetOutputStreamAttributes(%u) %08x", static_cast<u32>(a[1]), h));
            return h;
        };
        for (u32 slot : {15u, 16u})  // SetInputType / SetOutputType
            f.slots[slot] = [&, fwd, slot](Marshaler& m, const u64* a, usize n) -> u32 {
                const u32 h = fwd(m, slot, a, n);
                log(fmt("%s(%u,%s,%u) %08x", slot == 15 ? "SetInputType" : "SetOutputType", static_cast<u32>(a[1]),
                        sub_name(static_cast<GuestAddr>(a[2])).c_str(), static_cast<u32>(a[3]), h));
                return h;
            };
        f.slots[23] = [&, fwd](Marshaler& m, const u64* a, usize n) -> u32 {  // ProcessMessage
            const u32 msg = static_cast<u32>(a[1]);
            if (msg == kMftMessageSetD3DManager) {
                // SWD_D3D forwards it (Vitreo's decoder refuses: not aware);
                // no recorded session sends one to an application transform.
                if (mode & kSwdD3D) {
                    const u32 h = fwd(m, 23, a, n);
                    log(fmt("ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,%s) %08x", a[2] ? "other" : "0", h));
                    return h;
                }
                log(fmt("ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,%s) refused 80004001", a[2] ? "manager" : "0"));
                return E_NOTIMPL_HR;
            }
            const u32 h = fwd(m, 23, a, n);
            log(fmt("ProcessMessage(%s) %08x", message_name(msg).c_str(), h));
            return h;
        };
        f.slots[25] = [&, fwd](Marshaler& m, const u64* a, usize n) -> u32 {  // ProcessOutput
            const u32 cnt = static_cast<u32>(a[2]);
            const GuestAddr odb = static_cast<GuestAddr>(a[3]);
            const u32 ps = is64 ? 8 : 4;
            auto smp = [&] { return static_cast<GuestAddr>(m.read_ptr(odb + ps).value_or(0)); };
            const std::string given = cnt && odb ? sample_kind(smp()) : "no buffers";
            const u32 h = fwd(m, 25, a, n);
            if ((mode & kSwdSlow) && h == 0) now += 800'000;  // the probe's Sleep(80)
            if (h == 0 || h == mfsrc::kMfETransformStreamChange)
                log(fmt("ProcessOutput caller sample %s -> %08x out %s", given.c_str(), h,
                        cnt && odb ? sample_kind(smp()).c_str() : "-"));
            return h;
        };
    }
    auto flush = [&](const std::string& tag) {
        std::lock_guard<std::mutex> lock(log_mu);
        if (seen.empty()) got.push_back(tag + " calls: none");
        for (const auto& e : seen) got.push_back(tag + " call: " + e);
        seen.clear();
    };
    {
        u32 h = 0;
        const GuestAddr a = out_call(dec, 8, {}, &h);
        u32 x = 0;
        const bool aware = a && call_slot(a, 7 /* GetUINT32 */, {put_guid(mft::MF_SA_D3D_AWARE), alloc(4)}) == 0;
        (void)x;
        got.push_back(fmt("%s wrapper attrs -> %08x %s", tag.c_str(), h, aware ? "D3D aware" : "no MF_SA_D3D_AWARE"));
        if (mode) {
            auto u32_of = [&](const MfGuid& k) {
                const GuestAddr v = alloc(4);
                (void)marshaler.write_u32(v, 0);
                if (a) (void)call_slot(a, 7 /* GetUINT32 */, {put_guid(k), v});
                return rd32(v);
            };
            got.push_back(fmt("%s wrapper mode: %s%s d3d9 %u d3d11 %u", tag.c_str(),
                              mode & kSwdMore ? "answers more" : mode & kSwdBag ? "answers bag"
                              : mode & kSwdVpc ? "answers processor control" : mode & kSwdAnswer ? "answers" : "refuses",
                              mode & kSwdD3D ? " d3d" : "", u32_of(mft::MF_SA_D3D_AWARE), u32_of(mft::MF_SA_D3D11_AWARE)));
        }
        rel(a);
        if (mode & (kSwdLock1 | kSwdLock0)) {
            // SWD_LOCK1 / SWD_LOCK0: MF_ACTIVATE_MFT_LOCKED preset on the store.
            mgr.table().find_as<MfAttributeObject>(wattrs)->attrs.set_u32(marshaler, mftproto::kMF_ACTIVATE_MFT_LOCKED,
                                                                          (mode & kSwdLock1) ? 1u : 0u);
            got.push_back(tag + " preset MF_ACTIVATE_MFT_LOCKED -> 00000000");
        }
        std::lock_guard<std::mutex> lock(log_mu);
        seen.clear();
    }
    const GuestAddr vo = out_ptr();
    ASSERT_EQ(mf_create_video_renderer_activate(mgr, marshaler, kVideoWindow, vo), S_OK_HR);
    const GuestAddr act = static_cast<GuestAddr>(rd_ptr(vo));
    std::vector<std::string> pool;
    {
        Sess s = make_session();
        current = &s;
        // rp_partial with the decoder node between the source and the EVR.
        RpCase c = rp_partial("v.mp4", act, 0);
        {
            auto t = mgr.table().find_as<MfTopologyObject>(c.topo);
            ASSERT_TRUE(t);
            const auto nodes = t->nodes();
            ASSERT_EQ(nodes.size(), 2u);
            const GuestAddr sn = mgr.table().primary_cell(*nodes[0]), on = mgr.table().primary_cell(*nodes[1]);
            const GuestAddr no = out_ptr();
            ASSERT_EQ(mf_create_topology_node(mgr, marshaler, 2 /* MF_TOPOLOGY_TRANSFORM_NODE */, no), S_OK_HR);
            const GuestAddr xn = static_cast<GuestAddr>(rd_ptr(no));
            ASSERT_EQ(call_slot(xn, NSetObject, {dec}), 0u);
            ASSERT_EQ(call_slot(c.topo, TAddNode, {xn}), 0u);
            ASSERT_EQ(call_slot(sn, NConnect, {0, xn, 0}), 0u);
            ASSERT_EQ(call_slot(xn, NConnect, {0, on, 0}), 0u);
            rel(xn);
        }
        usize mk = s.types.size();
        got.push_back(fmt("%s SetTopology -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, c.topo})));
        ASSERT_TRUE(run_until(s, ms::kMESessionTopologyStatus, mk, true));
        quiet(s);
        flush(tag + " resolve");
        u32 h = 0;
        const GuestAddr dc = get_service(s.cell, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, h);
        got.push_back(fmt("%s display control -> %08x", tag.c_str(), h));
        if (mode) flush(tag + " display control");
        full_topology(s, tag, got);
        if (mode & (kSwdMore | kSwdBag | kSwdVpc)) flush(tag + " full topology");
        // swq_rates: the session's and the EVR's fastest unthinned rate.
        auto swq_rates = [&](const std::string& t) {
            got.push_back(fmt("%s monitor Hz: %u", t.c_str(), refresh_hz.load()));
            auto fl = [&](GuestAddr p) {
                float f = 0;
                const u32 b = rd32(p);
                std::memcpy(&f, &b, 4);
                return static_cast<double>(f);
            };
            u32 rh = 0;
            const GuestAddr srs = get_service(s.cell, ms::MF_RATE_CONTROL_SERVICE, ms::IID_IMFRateSupport, rh);
            const GuestAddr f = alloc(4);
            if (srs) {
                (void)marshaler.write_u32(f, 0);
                u32 x = call_slot(srs, RsFastest, {0, 0, f});
                got.push_back(fmt("%s session GetFastestRate(forward) -> %08x %.3f", t.c_str(), x, fl(f)));
                (void)marshaler.write_u32(f, 0);
                const float two = 2.0f;
                u32 bits = 0;
                std::memcpy(&bits, &two, 4);
                x = call_slot(srs, RsIsRate, {0, bits, f});
                got.push_back(fmt("%s session IsRateSupported(2.0) -> %08x %.3f", t.c_str(), x, fl(f)));
                rel(srs);
            } else {
                got.push_back(fmt("%s session rate support -> %08x", t.c_str(), rh));
            }
            const GuestAddr so = out_ptr();
            if (call_slot(act, 33 /* ActivateObject */, {put_guid(ms::IID_IMFMediaSink), so}) == 0) {
                const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(so));
                const GuestAddr ers = get_service(sink, ms::MF_RATE_CONTROL_SERVICE, ms::IID_IMFRateSupport, rh);
                if (ers) {
                    (void)marshaler.write_u32(f, 0);
                    u32 x = call_slot(ers, RsFastest, {0, 0, f});
                    got.push_back(fmt("%s evr GetFastestRate(forward) -> %08x %.3f", t.c_str(), x, fl(f)));
                    (void)marshaler.write_u32(f, 0);
                    x = call_slot(ers, RsFastest, {0, 1, f});
                    got.push_back(fmt("%s evr GetFastestRate(forward, thin) -> %08x %.3f", t.c_str(), x, fl(f)));
                    for (float r : {2.0f, 3.0f}) {
                        u32 bits = 0;
                        std::memcpy(&bits, &r, 4);
                        (void)marshaler.write_u32(f, 0);
                        x = call_slot(ers, RsIsRate, {0, bits, f});
                        got.push_back(fmt("%s evr IsRateSupported(%.1f) -> %08x %.3f", t.c_str(), static_cast<double>(r), x, fl(f)));
                    }
                    rel(ers);
                } else {
                    got.push_back(fmt("%s evr rate support -> %08x", t.c_str(), rh));
                }
                rel(sink);
            }
        };
        if (mode & kSwdQval) swq_rates(tag + " ready");
        // The pool the pipeline set up (ssa_session_body).
        GuestAddr allocator = 0;
        {
            const GuestAddr so = out_ptr();
            if (call_slot(act, 33 /* ActivateObject */, {put_guid(ms::IID_IMFMediaSink), so}) == 0) {
                const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(so));
                const GuestAddr ss = out_call(sink, 7 /* GetStreamSinkByIndex */, {0});
                if (ss) allocator = get_service(ss, ms::MR_VIDEO_ACCELERATION_SERVICE, ms::IID_IMFVideoSampleAllocator, h);
                rel(ss);
                rel(sink);
            }
        }
        auto free_row = [&](const std::string& t) {
            const GuestAddr cb = allocator ? rqi(allocator, mfdxgi::kIidIMFVideoSampleAllocatorCallback) : 0;
            const GuestAddr n = alloc(4);
            (void)marshaler.write_u32(n, 0);
            const u32 x = cb ? call_slot(cb, 4, {n}) : E_NOINTERFACE_HR;
            pool.push_back(fmt("%s -> %08x %u", t.c_str(), x, rd32(n)));
            rel(cb);
        };
        pool.push_back(std::string("ssa session resolved allocator: ") + (allocator ? "yes" : "none"));
        free_row("ssa session resolved GetFreeSampleCount");
        mk = s.types.size();
        got.push_back(fmt("%s Start -> %08x", tag.c_str(), start_empty(s)));
        ASSERT_TRUE(run_until(s, ms::kMESessionStarted, mk, true));
        for (int i = 0; i < 15; ++i) step();
        quiet(s);
        if (mode) flush(tag + " started");
        if (mode & kSwdQval) swq_rates(tag + " running");
        if (mode & kSwdQval) {
            // swq: each session rate change reaches the transform's IMFRateControl.
            u32 rh = 0;
            const GuestAddr rc = get_service(s.cell, ms::MF_RATE_CONTROL_SERVICE, ms::IID_IMFRateControl, rh);
            got.push_back(fmt("%s session rate control -> %08x", tag.c_str(), rh));
            const std::pair<const char*, std::pair<bool, float>> rates[] = {
                {"SetRate(FALSE,2)", {false, 2.0f}}, {"SetRate(TRUE,2)", {true, 2.0f}}, {"SetRate(FALSE,1)", {false, 1.0f}}};
            const char* phases[] = {" rate 2", " rate thin 2", " rate 1"};
            for (usize k = 0; k < 3 && rc; ++k) {
                u32 bits = 0;
                std::memcpy(&bits, &rates[k].second.second, 4);
                mk = s.types.size();
                got.push_back(fmt("%s %s -> %08x", tag.c_str(), rates[k].first,
                                  call_slot(rc, RcSetRate, {rates[k].second.first ? 1u : 0u, bits})));
                EXPECT_TRUE(run_until(s, ms::kMESessionRateChanged, mk, true));
                // The first phase plays to the end (recorded "MF_TOPOSTATUS_ENDED"
                // before the thinned rate change).
                for (int i = 0; i < (k == 0 ? 60 : 15); ++i) step();
                quiet(s);
                flush(tag + phases[k]);
            }
            rel(rc);
        }
        mk = s.types.size();
        got.push_back(fmt("%s Pause -> %08x", tag.c_str(), call_slot(s.cell, SPause, {})));
        ASSERT_TRUE(wait_still(s, ms::kMESessionPaused, mk));
        quiet(s);
        if (!mode) {
            // The probe's ss_settle(200) after MESessionPaused.
            for (int i = 0; i < 10; ++i) step();
            quiet(s);
            free_row("ssa session paused GetFreeSampleCount");
        }
        if (mode) flush(tag + " paused");
        if (dc) {
            display_rows(tag + " paused", dc, got);
            image_row(tag + " paused", dc, got);
        }
        flush(tag + " playing");
        mk = s.types.size();
        got.push_back(fmt("%s Stop -> %08x", tag.c_str(), call_slot(s.cell, SStop, {})));
        ASSERT_TRUE(run_until(s, ms::kMESessionStopped, mk, true));
        quiet(s);
        if (mode) flush(tag + " stopped");
        free_row("ssa session stopped GetFreeSampleCount");
        ss_close(s, tag, got);
        free_row("ssa session closed GetFreeSampleCount");
        flush(tag + " closed");
        if (mode & (kSwdLock1 | kSwdLock0)) {
            const auto v = mgr.table().find_as<MfAttributeObject>(wattrs)->attrs.get_u32(mftproto::kMF_ACTIVATE_MFT_LOCKED);
            got.push_back(fmt("%s final MF_ACTIVATE_MFT_LOCKED -> %08x %u", tag.c_str(), v ? 0u : 0xC00D36E6u, v.value_or(0xCCCCCCCCu)));
        }
        rel(allocator);
        rel(dc);
        current = nullptr;
        rel(s.cell);
        s.obj.reset();
        rp_free(c);
    }
    rel(act);
    rel(dec);
    rel(wattrs);
    rel(inner);
    detach_video();
    EXPECT_GT(frames_presented.load(), 0);
    auto normalize = [](std::vector<std::string> v) {
        // One store's attribute rows compare as a set (as EvrSessionRowsReplay).
        auto store = [](const std::string& r) -> std::string {
            // The started phase's two GetService rows (the clock after the
            // first output, the rate support) come in either order (x64
            // "swk session": rate support first; x86 and "swm": the clock).
            if (const auto at = r.find(" started call: GS GetService("); at != std::string::npos) return r.substr(0, at + 29);
            for (const char* k : {" attrs ", " renderer input type "}) {
                const auto at = r.find(k);
                if (at != std::string::npos && r.find(" count ", at) != at + std::strlen(k) - 1) return r.substr(0, at + std::strlen(k));
            }
            return {};
        };
        for (usize i = 0; i < v.size();) {
            const std::string p = store(v[i]);
            usize j = i + 1;
            if (!p.empty())
                while (j < v.size() && store(v[j]) == p) ++j;
            std::sort(v.begin() + static_cast<long>(i), v.begin() + static_cast<long>(j));
            i = j;
        }
        // The started phase's NotifyQualityEvent rows as a set, after the rest.
        std::vector<std::string> qa2;
        for (auto it = v.begin(); it != v.end();)
            if (it->find(" started call: QA2 NotifyQualityEvent(") != std::string::npos) {
                qa2.push_back(*it);
                it = v.erase(it);
            } else {
                ++it;
            }
        std::sort(qa2.begin(), qa2.end());
        v.insert(v.end(), qa2.begin(), qa2.end());
        return v;
    };
    // EXCUSED: the playing phase's COMMAND_DRAIN. Windows' H.264 decoder
    // inside the wrapper gives its first output only after the drain at the
    // end of v.mp4 (its first ProcessOutput row follows the DRAIN row);
    // Vitreo's outputs from the first frames, so the session's pull does not
    // reach the source's end inside the phase (it drains there when it does:
    // pull_transform). The call protocol itself (mf_transform_protocol.hpp)
    // is compared row for row.
    // EXCUSED (timing): the probe's quality counts and qval rows (how many
    // notifications a phase holds depends on when they were delivered:
    // Windows delivers after the output, "qval ... since out"), and the
    // NotifyQualityEvent rows outside the started phase (Windows' EVR
    // presents two more frames at the Pause edge, "lag 2"). The started
    // phase's NotifyQualityEvent rows are compared as a set (delivered
    // asynchronously, their place among the session's calls is timing);
    // the values are checked against their rules below.
    // EXCUSED: a decode landing at the Pause edge (x64 "swb session paused
    // call: GetOutputStreamInfo / ProcessOutput", absent from x86).
    auto owed = [](const std::string& r) {
        return r == "sw session playing call: ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN) 00000000" ||
               r == "swq session rate 2 call: ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN) 00000000" ||
               r.find(" session started call: ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN) 00000000") != std::string::npos ||
               (r.find(" call: QA2 NotifyQualityEvent(") != std::string::npos && r.find(" started call: ") == std::string::npos) ||
               r.find(" quality counts: ") != std::string::npos || r.find(" qval ") != std::string::npos ||
               r.find(" paused call: GetOutputStreamInfo(") != std::string::npos ||
               r.find(" paused call: ProcessOutput caller sample") != std::string::npos;
    };
    auto handed = [](const std::vector<std::string>& v) {
        std::vector<std::string> out;
        for (const auto& r : v) {
            const auto at = r.find(" call: ");
            if (at == std::string::npos) continue;
            const std::string c = r.substr(at + 7);
            if (c.rfind("ProcessOutput caller sample", 0) == 0 || c.rfind("SetInputType(", 0) == 0 ||
                c.rfind("SetOutputType(", 0) == 0)
                out.push_back(c);
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    };
    const auto recorded = m6.section(section);
    std::vector<std::string> want_rows, got_rows;
    for (const auto& r : recorded)
        if (!owed(r)) want_rows.push_back(r);
    for (const auto& r : got)
        if (!owed(r)) got_rows.push_back(r);
    if (mode & kSwdSlow) {
        // A late pipeline moves calls between the probe's phases (the x64 and
        // x86 runs differ there too): the calls compare as one set per
        // section, the other rows as a sorted list.
        auto phase_free = [](const std::vector<std::string>& v) {
            std::vector<std::string> calls, other;
            for (const auto& r : v) {
                const auto at = r.find(" call: ");
                if (at == std::string::npos) other.push_back(r);
                else calls.push_back(r.substr(at));
            }
            std::sort(calls.begin(), calls.end());
            calls.erase(std::unique(calls.begin(), calls.end()), calls.end());
            std::sort(other.begin(), other.end());
            calls.insert(calls.end(), other.begin(), other.end());
            return calls;
        };
        expect_rows(phase_free(want_rows), phase_free(got_rows));
    } else {
        expect_rows(normalize(want_rows), normalize(got_rows));
    }
    EXPECT_EQ(handed(recorded), handed(got));
    if (mode & kSwdMore) {
        // The values' rules (mf_transform_protocol.hpp notify_quality; recorded
        // "qval" rows): every latency >= 0, at most one lag per latency (a
        // lag only for a frame presented while the clock runs).
        std::lock_guard<std::mutex> lock(log_mu);
        // (Under the fixture's stepped clock a latency is the clock's steps
        // during the render, so only its sign is checked.)
        ASSERT_FALSE(latencies.empty());
        // Recorded "qval 1: latency value 0 | clock 0": the prerolled frame
        // is mixed while the clock is stopped.
        EXPECT_EQ(latencies.front(), 0);
        for (i64 x : latencies) EXPECT_GE(x, 0);
        EXPECT_FALSE(lags.empty());
        EXPECT_LE(lags.size(), latencies.size());
    }
    // The pool rows of == EVR stream sink allocator's session half, the
    // paused count included (the mixer's input and the one sample the
    // stream sink kept hold two of the four surfaces; the presenter's
    // scheduled frames are its own).
    if (mode) return;
    std::vector<std::string> want;
    for (const auto& r : m6.section("EVR stream sink allocator"))
        if (r.rfind("ssa session resolved", 0) == 0 || r.rfind("ssa session stopped GetFree", 0) == 0 ||
            r.rfind("ssa session paused GetFree", 0) == 0 || r.rfind("ssa session closed GetFree", 0) == 0)
            want.push_back(r);
    expect_rows(want, pool);
    // The section's session rows (its operations and events): the probe ran
    // them over the same topology as this section's session, without the
    // rate phases. Each recorded row is one this session produced (as many
    // times), so this run replays them; the order of this session's rows
    // is the one compared above.
    std::map<std::string, int> produced;
    for (const auto& r : got)
        if (r.rfind(tag + " ", 0) == 0) ++produced["ssa session " + r.substr(tag.size() + 1)];
    for (const auto& r : m6.section("EVR stream sink allocator")) {
        if (r.rfind("ssa session ", 0) != 0 || r.find(" GetFreeSampleCount ") != std::string::npos ||
            r.rfind("ssa session resolved", 0) == 0)
            continue;
        EXPECT_GT(produced[r]--, 0) << "recorded " << r << " not produced by this session";
    }
}

// mf_m6_session_probe "== Renderer activate ids" (tools/oracle_probe/
// mf_m6_renderer_sections.c rp_activate_ids_body): the activates' IPersist
// class ids, the sinks' (none), and the full topology's output-node
// MF_TOPONODE_TRANSFORM_OBJECTID == the activate's class id, over av.mp4
// into the SAR and the EVR.
TEST_P(MfEvrSessionTest, RendererActivateIdsRowsReplay) {
    attach_audio(44100, 2, 0x3);
    attach_video();
    const MfGuid iid_persist = MfObjectTable::iid(MfIface::Persist);
    std::vector<std::string> got;
    auto class_id = [&](const std::string& tag, GuestAddr u) {
        u32 h = 0;
        const GuestAddr p = rqi(u, iid_persist, &h);
        got.push_back(fmt("%s QI IPersist -> %08x", tag.c_str(), h));
        const GuestAddr ps = rqi(u, kIID_IPersistStream, &h);
        got.push_back(fmt("%s QI IPersistStream -> %08x", tag.c_str(), h));
        rel(ps);
        MfGuid id{};
        if (p) {
            const GuestAddr g = alloc(16);
            const u32 hc = call_slot(p, 3, {g});
            (void)MfAttributeStore::read_guid(marshaler, g, id);
            got.push_back(fmt("%s GetClassID -> %08x %s", tag.c_str(), hc, guid_text(id).c_str()));
            rel(p);
        }
        return id;
    };
    // rp_qi_list's IIDs, in its order.
    auto qi_list = [&](GuestAddr u) {
        const std::pair<MfGuid, const char*> iids[] = {
            {ms::IID_IMFTransform, "IID_IMFTransform"},
            {ms::IID_IMFVideoDeviceID, "IID_IMFVideoDeviceID"},
            {ms::IID_IMFTopologyServiceLookupClient, "IID_IMFTopologyServiceLookupClient"},
            {ms::IID_IMFGetService, "IID_IMFGetService"},
            {ms::IID_IMFVideoMixerControl, "IID_IMFVideoMixerControl"},
            {ms::IID_IMFVideoMixerControl2, "IID_IMFVideoMixerControl2"},
            {ms::IID_IMFVideoProcessor, "IID_IMFVideoProcessor"},
            {ms::IID_IMFVideoMixerBitmap, "IID_IMFVideoMixerBitmap"},
            {ms::IID_IMFVideoPositionMapper, "IID_IMFVideoPositionMapper"},
            {ms::IID_IMFAttributes, "IID_IMFAttributes"},
            {ms::IID_IMFQualityAdvise, "IID_IMFQualityAdvise"},
            {kIID_IMarshal, "IID_IMarshal"},
            {ms::IID_IMFVideoPresenter, "IID_IMFVideoPresenter"},
            {ms::IID_IMFClockStateSink, "IID_IMFClockStateSink"},
            {ms::IID_IMFVideoDisplayControl, "IID_IMFVideoDisplayControl"},
            {ms::IID_IMFRateSupport, "IID_IMFRateSupport"},
            {ms::IID_IMFShutdown, "IID_IMFShutdown"},
            {ms::IID_IDirect3DDeviceManager9, "IID_IDirect3DDeviceManager9"},
            {ms::IID_IMFVideoSampleAllocator, "IID_IMFVideoSampleAllocator"},
            {mfdxgi::kIidIMFVideoSampleAllocatorCallback, "IID_IMFVideoSampleAllocatorCallback"},
            {ms::IID_IMFSample, "IID_IMFSample"},
            {mfdxgi::kIidIMFTrackedSample, "IID_IMFTrackedSample"},
            {ms::IID_IMFDesiredSample, "IID_IMFDesiredSample"},
        };
        std::string list;
        for (const auto& [iid, name] : iids) {
            u32 h = 0;
            const GuestAddr p = rqi(u, iid, &h);
            if (h != S_OK_HR || !p) continue;
            list += (list.empty() ? "" : " ") + std::string(name);
            rel(p);
        }
        return list.empty() ? std::string("none") : list;
    };
    got.push_back("ids probe window: created");
    const GuestAddr ao = out_ptr(), vo = out_ptr();
    got.push_back(fmt("ids MFCreateAudioRendererActivate -> %08x", mf_create_audio_renderer_activate(mgr, marshaler, ao)));
    got.push_back(fmt("ids MFCreateVideoRendererActivate -> %08x", mf_create_video_renderer_activate(mgr, marshaler, kVideoWindow, vo)));
    GuestAddr sar = static_cast<GuestAddr>(rd_ptr(ao)), evr = static_cast<GuestAddr>(rd_ptr(vo));
    const MfGuid sar_id = class_id("ids SAR activate", sar), evr_id = class_id("ids EVR activate", evr);
    for (auto [act, tag] : {std::pair<GuestAddr, const char*>{evr, "ids EVR sink"}, {sar, "ids SAR sink"}}) {
        const GuestAddr so = out_ptr();
        (void)marshaler.write_ptr(so, 0);
        if (call_slot(act, 33 /* ActivateObject */, {put_guid(ms::IID_IMFMediaSink), so}) == 0) {
            const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(so));
            (void)class_id(tag, sink);
            rel(sink);
        }
        (void)call_slot(act, 34 /* ShutdownObject */, {});
    }
    rel(sar);
    rel(evr);
    // Fresh activates for the session, as the probe's rp_partial makes them.
    ASSERT_EQ(mf_create_audio_renderer_activate(mgr, marshaler, ao), S_OK_HR);
    ASSERT_EQ(mf_create_video_renderer_activate(mgr, marshaler, kVideoWindow, vo), S_OK_HR);
    sar = static_cast<GuestAddr>(rd_ptr(ao));
    evr = static_cast<GuestAddr>(rd_ptr(vo));
    {
        Sess s = make_session();
        current = &s;
        RpCase c = rp_partial("av.mp4", evr, sar);
        const std::string tag = "ids session";
        const usize mk = s.types.size();
        got.push_back(fmt("%s SetTopology -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, c.topo})));
        ASSERT_TRUE(run_until(s, ms::kMESessionTopologyStatus, mk, true));
        quiet(s);
        const GuestAddr o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        const u32 h = is64 ? call_slot(s.cell, SFullTopology, {1, 0, o}) : call_slot(s.cell, SFullTopology, {1, 0, 0, o});
        const GuestAddr topo = h == 0 ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
        if (auto t = mgr.table().find_as<MfTopologyObject>(topo)) {
            const auto nodes = t->nodes();
            for (usize i = 0; i < nodes.size(); ++i) {
                const auto& n = nodes[i];
                // rp_node_unknowns: every VT_UNKNOWN value but the source's own three.
                for (const auto& it : n->attrs.items()) {
                    if (it.vt != kVtUnknown || !it.punk || it.key == ms::MF_TOPONODE_SOURCE ||
                        it.key == ms::MF_TOPONODE_PRESENTATION_DESCRIPTOR || it.key == ms::MF_TOPONODE_STREAM_DESCRIPTOR)
                        continue;
                    got.push_back(fmt("ids full node %zu %s value interfaces: %s", i, guid_text(it.key).c_str(),
                                      qi_list(it.punk).c_str()));
                }
                if (n->type() != static_cast<u32>(MfNodeType::Output)) continue;
                const auto id = n->attrs.get(ms::MF_TOPONODE_TRANSFORM_OBJECTID);
                const MfGuid g = id ? id->guid : MfGuid{};
                got.push_back(fmt("ids full output node %zu TRANSFORM_OBJECTID -> %08x %s %s", i, id ? 0u : 0xC00D36E6u,
                                  guid_text(g).c_str(),
                                  g == sar_id ? "SAR activate class" : g == evr_id ? "EVR activate class" : "other"));
                const GuestAddr ss = rqi(n->object(), ms::IID_IMFStreamSink);
                if (ss) {
                    const GuestAddr ms_ = out_call(ss, 7 /* IMFStreamSink::GetMediaSink */, {});
                    if (ms_) {
                        (void)class_id(fmt("ids full output node %zu media sink", i), ms_);
                        rel(ms_);
                    }
                    rel(ss);
                }
            }
        }
        rel(topo);
        ss_close(s, tag, got);
        current = nullptr;
        rel(s.cell);
        s.obj.reset();
        rp_free(c);
    }
    rel(sar);
    rel(evr);
    detach_video();
    detach_audio();
    // Deviations: the activates' IPersistStream (Load / Save) is refused
    // ("SAR activate QI yes: ...IPersistStream" is a plan open row). Design
    // decision 6 (as EvrSessionRowsReplay's filter): Vitreo's decoder is not
    // D3D aware, so only the output node carries the presenter
    // ({b8aa3129-...}); the recorded source / decoder node values of Windows'
    // D3D-aware decoder are left out.
    std::vector<std::string> want, outputs;
    const auto rows = m6.section("Renderer activate ids");
    for (const auto& r : rows)
        if (r.rfind("ids full output node ", 0) == 0) outputs.push_back("ids full node " + r.substr(21, r.find(' ', 21) - 21) + " ");
    for (const auto& r : rows) {
        if (r.find(" activate QI IPersistStream -> ") != std::string::npos) continue;
        if (r.find(" value interfaces: ") != std::string::npos) {
            bool keep = false;
            for (const auto& o : outputs)
                if (r.rfind(o + "{b8aa3129-", 0) == 0) keep = true;
            if (!keep) continue;
        }
        want.push_back(r);
    }
    std::vector<std::string> mine;
    for (const auto& r : got)
        if (r.find(" activate QI IPersistStream -> ") == std::string::npos) mine.push_back(r);
    EXPECT_GT(want.size(), 25u);
    expect_rows(want, mine);
}

// mf_m6_session_probe "== EVR scrub session", the probe presenter's half
// (rp_scrub_body custom = 1, recorded on winoracle-gpu): the probe EVR
// (MFCreateVideoRenderer + InitializeRenderer(NULL, probe presenter), its
// stream sink 0 as the output node's object) inside a session at rate 0.
// Each Start at rate 0 sends the presenter OnClockStart then
// MFVP_MESSAGE_STEP(1); the probe presenter pulls every frame the mixer
// makes and never sends EC_SCRUB_TIME, so the source plays to its end and
// each Start ends in MEEndOfPresentation (no MESessionScrubSampleComplete).
// The session's rate evaluations on the EVR (two per capability update,
// one per SetRate: the presenter's "QI(presenter) IID_IMFRateSupport no"
// rows, one per call the EVR forwards) are thread-timed among the other
// calls of their phase (x64 and x86 differ), so rate_last compares them as
// their own sequence per phase. The one "QI(presenter) {83a4ce40-...} no"
// after InitializeRenderer is the EVR's trusted-video check
// (EvrPluginHost::trusted_check).
class MfEvrHostedSessionTest : public mftest::evrprobe::EvrProbeKit<MfEvrSessionTest> {
protected:
    static bool rate_row(const std::string& r) {
        for (const char* k : {" call: QI(presenter) IID_IMFRateSupport", " call: GetFastestRate(", " call: GetSlowestRate(",
                              " call: IsRateSupported("})
            if (r.find(k) != std::string::npos) return true;
        return false;
    }
    /// Within each run of rows of one "<tag> call: " phase, the rate rows
    /// after the others, each kind in its own order.
    static std::vector<std::string> rate_last(const std::vector<std::string>& rows) {
        std::vector<std::string> out, rates;
        std::string phase;
        auto close = [&] {
            out.insert(out.end(), rates.begin(), rates.end());
            rates.clear();
        };
        for (const auto& r : rows) {
            const usize at = r.find(" call: ");
            const std::string ph = at == std::string::npos ? std::string() : r.substr(0, at);
            if (ph != phase) {
                close();
                phase = ph;
            }
            if (!ph.empty() && rate_row(r)) {
                // The probe log counts a repeat (" xN"); where the repeats
                // fall among other calls is thread-timed, so each counts once.
                usize n = 1;
                std::string row = r;
                const usize x = r.rfind(" x");
                if (x != std::string::npos && x + 2 < r.size() &&
                    r.find_first_not_of("0123456789", x + 2) == std::string::npos) {
                    n = std::stoul(r.substr(x + 2));
                    row = r.substr(0, x);
                }
                rates.insert(rates.end(), n, row);
            } else {
                out.push_back(r);
            }
        }
        close();
        return out;
    }
    bool posted_within(Sess& s, u32 type, usize from, int steps) {
        for (int i = 0; i < steps; ++i) {
            drain(s, true);
            if (seen(s, type, from)) return true;
            step();
        }
        drain(s, true);
        return seen(s, type, from);
    }
    /// rp_set_rate on the session's IMFRateControl, the probe's wait.
    void probe_set_rate(Sess& s, const std::string& tag, float rate, std::vector<std::string>& got) {
        u32 rh = 0;
        const GuestAddr rc = get_service(s.cell, ms::MF_RATE_CONTROL_SERVICE, ms::IID_IMFRateControl, rh);
        ASSERT_NE(rc, 0u);
        u32 bits = 0;
        std::memcpy(&bits, &rate, 4);
        cpu.sse.xmm[2].u32_[0] = bits;
        const usize mk = s.types.size();
        const u32 h = call_slot(rc, RcSetRate, {0, bits});
        got.push_back(fmt("%s SetRate(%.1f) -> %08x", tag.c_str(), static_cast<double>(rate), h));
        if (h == 0 && !posted_within(s, ms::kMESessionRateChanged, mk, 25))
            got.push_back(tag + " MESessionRateChanged: not posted within 5000 ms");
        rel(rc);
    }
    /// The output node of @p topo gets @p ss (rp_rate_probe_body).
    u32 set_output_object(GuestAddr topo, GuestAddr ss) {
        u32 r = 0x80004005u;
        const GuestAddr n = alloc(4);
        (void)call_slot(topo, TGetNodeCount, {n});
        for (u32 i = 0; i < rd32(n); ++i) {
            const GuestAddr node = out_call(topo, TGetNode, {i});
            const GuestAddr ty = alloc(4);
            (void)call_slot(node, 35 /* GetNodeType */, {ty});
            if (rd32(ty) == 0 /* MF_TOPOLOGY_OUTPUT_NODE */) r = call_slot(node, NSetObject, {ss});
            rel(node);
        }
        return r;
    }
};

TEST_P(MfEvrHostedSessionTest, ScrubSessionProbePresenterRowsReplay) {
    attach_video();
    const GuestAddr ao = out_ptr();
    ASSERT_EQ(mf_create_video_renderer_activate(mgr, marshaler, kVideoWindow, ao), S_OK_HR);
    const GuestAddr act = static_cast<GuestAddr>(rd_ptr(ao));
    std::vector<std::string> got;
    const std::string tag = "scrub probe presenter";
    got.push_back(tag + " probe window: created");
    RpCase c = rp_partial("v.mp4", act, 0);
    auto p = probe_presenter(true);
    GuestAddr o = out_ptr();
    ASSERT_EQ(mf_create_video_renderer(mgr, marshaler, put_guid(ms::IID_IMFMediaSink), o), S_OK_HR);
    const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(o));
    const GuestAddr vr = rqi(sink, ms::IID_IMFVideoRenderer);
    ASSERT_NE(vr, 0u);
    got.push_back(fmt("%s InitializeRenderer(NULL, probe presenter) -> %08x", tag.c_str(), call_slot(vr, 3, {0, p->pres})));
    const GuestAddr ss = out_call(sink, 7 /* GetStreamSinkByIndex */, {0});
    ASSERT_NE(ss, 0u);
    {
        const GuestAddr n = alloc(4);
        (void)call_slot(c.topo, TGetNodeCount, {n});
        for (u32 i = 0; i < rd32(n); ++i) {
            const GuestAddr node = out_call(c.topo, TGetNode, {i});
            const GuestAddr ty = alloc(4);
            (void)call_slot(node, 35 /* GetNodeType */, {ty});
            if (rd32(ty) == 0 /* MF_TOPOLOGY_OUTPUT_NODE */) EXPECT_EQ(call_slot(node, NSetObject, {ss}), 0u);
            rel(node);
        }
    }
    flush_probe_log(*p, tag + " initialize", got);
    {
        Sess s = make_session();
        current = &s;
        usize mk = s.types.size();
        got.push_back(fmt("%s SetTopology -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, c.topo})));
        ASSERT_TRUE(run_until(s, ms::kMESessionTopologyStatus, mk, true));
        quiet(s);
        u32 h = 0;
        const GuestAddr dc = get_service(s.cell, ms::MR_VIDEO_RENDER_SERVICE, ms::IID_IMFVideoDisplayControl, h);
        got.push_back(fmt("%s display control -> %08x", tag.c_str(), h));
        flush_probe_log(*p, tag + " ready", got);
        set_rate(s, tag + " stopped", 0.0f, got);
        flush_probe_log(*p, tag + " rate 0", got);
        const struct { const char* name; const char* phase; i64 at; } starts[] = {
            {"Start(0.2 s)", "scrub 0.2 s", 2000000}, {"Start(0.5 s)", "scrub 0.5 s", 5000000}, {"Start(current)", "scrub current", -1}};
        for (const auto& st : starts) {
            mk = s.types.size();
            got.push_back(fmt("%s %s at rate 0 -> %08x", tag.c_str(), st.name, st.at < 0 ? start_empty(s) : start_i8(s, st.at)));
            EXPECT_TRUE(run_until(s, ms::kMESessionStarted, mk, true)) << st.name;
            EXPECT_TRUE(run_until(s, ms::kMEEndOfPresentation, mk, true)) << st.name;  // within the probe's ss_settle(500)
            quiet(s);
            flush_probe_log(*p, tag + " " + st.phase, got);
            if (dc) image_row(tag + " " + st.phase, dc, got);
        }
        {
            u32 rh = 0;
            const GuestAddr rc = get_service(s.cell, ms::MF_RATE_CONTROL_SERVICE, ms::IID_IMFRateControl, rh);
            ASSERT_NE(rc, 0u);
            const float one = 1.0f;
            u32 bits = 0;
            std::memcpy(&bits, &one, 4);
            cpu.sse.xmm[2].u32_[0] = bits;
            mk = s.types.size();
            got.push_back(fmt("%s scrubbing SetRate(1.0) -> %08x", tag.c_str(), call_slot(rc, RcSetRate, {0, bits})));
            if (!posted_within(s, ms::kMESessionRateChanged, mk, 25))
                got.push_back(tag + " scrubbing MESessionRateChanged: not posted within 5000 ms");
            rel(rc);
        }
        flush_probe_log(*p, tag + " rate 1", got);
        mk = s.types.size();
        got.push_back(fmt("%s Start(current) at rate 1 -> %08x", tag.c_str(), start_empty(s)));
        if (!posted_within(s, ms::kMESessionEnded, mk, 75)) got.push_back(tag + " MESessionEnded: not posted within 15000 ms");
        quiet(s);
        ss_flush(s, tag, got);
        flush_probe_log(*p, tag + " played", got);
        ss_close(s, tag, got);
        flush_probe_log(*p, tag + " closed", got);
        rel(dc);
        current = nullptr;
        rel(s.cell);
        s.obj.reset();
    }
    (void)call_slot(sink, 11 /* Shutdown */, {});
    rel(ss);
    rel(vr);
    rel(sink);
    release_probe(*p);
    rp_free(c);
    rel(act);
    detach_video();
    std::vector<std::string> want;
    for (const auto& r : m6.section("EVR scrub session"))
        if (r.rfind(tag + " ", 0) == 0) want.push_back(r);
    expect_rows(rate_last(want), rate_last(got));
}

// == EVR rate probe "rate probe" and "trusted bracket" (rp_rate_probe_body):
// a probe presenter answering (or refusing) IMFRateSupport under a session
// that scrubs, then plays; every rate evaluation the session makes on the
// EVR reaches the presenter as GetFastestRate(FORWARD, TRUE) +
// (REVERSE, TRUE), and the EVR's own IMFRateSupport called directly asks
// the presenter and leaves the caller's value untouched.
TEST_P(MfEvrHostedSessionTest, RateProbeRowsReplay) {
    for (const bool answer : {false, true}) {
        const std::string tag = answer ? "rate probe" : "trusted bracket";
        const bool full = answer;
        attach_video();
        const GuestAddr ao = out_ptr();
        ASSERT_EQ(mf_create_video_renderer_activate(mgr, marshaler, kVideoWindow, ao), S_OK_HR);
        const GuestAddr act = static_cast<GuestAddr>(rd_ptr(ao));
        std::vector<std::string> got;
        got.push_back(tag + " probe window: created");
        RpCase c = rp_partial("v.mp4", act, 0);
        got.push_back(tag + " after partial topology: -");
        auto p = probe_presenter(true);
        p->answer_rates = answer;
        p->mixer_constrict = answer;
        GuestAddr o = out_ptr();
        ASSERT_EQ(mf_create_video_renderer(mgr, marshaler, put_guid(ms::IID_IMFMediaSink), o), S_OK_HR);
        const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(o));
        flush_probe_log(*p, tag + " after MFCreateVideoRenderer", got);
        const GuestAddr vr = rqi(sink, ms::IID_IMFVideoRenderer);
        ASSERT_NE(vr, 0u);
        got.push_back(fmt("%s InitializeRenderer(NULL, probe presenter) -> %08x", tag.c_str(), call_slot(vr, 3, {0, p->pres})));
        flush_probe_log(*p, tag + " after InitializeRenderer", got);
        const GuestAddr sso = out_ptr();
        got.push_back(fmt("%s GetStreamSinkByIndex(0) -> %08x", tag.c_str(), call_slot(sink, 7, {0, sso})));
        const GuestAddr ss = static_cast<GuestAddr>(rd_ptr(sso));
        ASSERT_NE(ss, 0u);
        flush_probe_log(*p, tag + " after GetStreamSinkByIndex", got);
        got.push_back(fmt("%s output node SetObject(stream sink) -> %08x", tag.c_str(), set_output_object(c.topo, ss)));
        flush_probe_log(*p, tag + " after SetObject", got);
        {
            Sess s = make_session();
            current = &s;
            flush_probe_log(*p, tag + " after MFCreateMediaSession", got);
            usize mk = s.types.size();
            got.push_back(fmt("%s SetTopology -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, c.topo})));
            ASSERT_TRUE(run_until(s, ms::kMESessionTopologyStatus, mk, true));
            quiet(s);
            flush_probe_log(*p, tag + " ready", got);
            if (full) {
                u32 h = 0;
                const GuestAddr ers = get_service(sink, ms::MF_RATE_CONTROL_SERVICE, ms::IID_IMFRateSupport, h);
                got.push_back(fmt("%s EVR MF_RATE_CONTROL_SERVICE IMFRateSupport -> %08x", tag.c_str(), h));
                ASSERT_NE(ers, 0u);
                const float minus99 = -99.0f;
                u32 m99 = 0;
                std::memcpy(&m99, &minus99, 4);
                const GuestAddr r = alloc(4);
                auto rd = [&] {
                    float v = 0;
                    const u32 b = rd32(r);
                    std::memcpy(&v, &b, 4);
                    return fmt("%g", static_cast<double>(v));
                };
                ASSERT_TRUE(memory.write_u32(r, m99).is_ok());
                u32 x = call_slot(ers, 4 /* GetFastestRate */, {0, 0, r});
                got.push_back(fmt("%s EVR GetFastestRate(forward,0) -> %08x %s", tag.c_str(), x, rd().c_str()));
                flush_probe_log(*p, tag + " direct fastest", got);
                ASSERT_TRUE(memory.write_u32(r, m99).is_ok());
                x = call_slot(ers, 3 /* GetSlowestRate */, {0, 0, r});
                got.push_back(fmt("%s EVR GetSlowestRate(forward,0) -> %08x %s", tag.c_str(), x, rd().c_str()));
                flush_probe_log(*p, tag + " direct slowest", got);
                ASSERT_TRUE(memory.write_u32(r, m99).is_ok());
                const float two = 2.0f;
                u32 tb = 0;
                std::memcpy(&tb, &two, 4);
                cpu.sse.xmm[2].u32_[0] = tb;
                x = call_slot(ers, 5 /* IsRateSupported */, {0, tb, r});
                got.push_back(fmt("%s EVR IsRateSupported(0,2) -> %08x %s", tag.c_str(), x, rd().c_str()));
                flush_probe_log(*p, tag + " direct supported", got);
                rel(ers);
                probe_set_rate(s, tag + " stopped", 0.0f, got);
                flush_probe_log(*p, tag + " rate 0", got);
                mk = s.types.size();
                got.push_back(fmt("%s Start(0.2 s) at rate 0 -> %08x", tag.c_str(), start_i8(s, 2000000)));
                EXPECT_TRUE(run_until(s, ms::kMESessionStarted, mk, true));
                EXPECT_TRUE(run_until(s, ms::kMEEndOfPresentation, mk, true));
                quiet(s);
                flush_probe_log(*p, tag + " scrub 0.2 s", got);
                probe_set_rate(s, tag + " scrubbing", 1.0f, got);
                flush_probe_log(*p, tag + " rate 1", got);
                mk = s.types.size();
                got.push_back(fmt("%s Start(current) at rate 1 -> %08x", tag.c_str(), start_empty(s)));
                if (!posted_within(s, ms::kMESessionEnded, mk, 75)) got.push_back(tag + " MESessionEnded: not posted within 15000 ms");
                quiet(s);
                flush_probe_log(*p, tag + " played", got);
            }
            ss_flush(s, tag, got);
            ss_close(s, tag, got);
            flush_probe_log(*p, tag + " closed", got);
            current = nullptr;
            rel(s.cell);
            s.obj.reset();
        }
        (void)call_slot(sink, 11 /* Shutdown */, {});
        rel(ss);
        rel(vr);
        rel(sink);
        release_probe(*p);
        rp_free(c);
        rel(act);
        detach_video();
        std::vector<std::string> want;
        for (const auto& r : m6.section("EVR rate probe"))
            if (r.rfind(tag + " ", 0) == 0) want.push_back(r);
        SCOPED_TRACE(tag);
        expect_rows(rate_last(want), rate_last(got));
    }
}

// == EVR rate phases (rp_rate_phases_body): a probe presenter answering
// IMFRateSupport under one session per step list; the replay compares the
// operations' rows and each phase's rate rows (the section's subject). Two
// rate evaluations per capability update (topology ready, Start, Pause,
// Stop, Close; Close from started or paused stops first), one per SetRate
// (an IsRateSupported(thin, rate, NULL) first for a new rate other than 0
// and 1), one at the end of the presentation before its stop's.
class MfEvrRatePhasesTest : public MfEvrHostedSessionTest {
protected:
    enum Op { Start0, StartCur, Pause, Stop, Rate, WaitEnd };
    struct Step {
        Op op;
        float rate;
        const char* name;
    };
    void replay(const std::string& tag, const std::vector<Step>& steps);
};

// The probe's step lists (section_evr_rate_phases). The hosted EVR's
// end-of-segment marker waits for the running clock to pass the last
// sample's end (== EVR end timing), so 300 ms after Start(0) the session
// has MEEndOfPresentation but not MESessionEnded, as on Windows.
TEST_P(MfEvrRatePhasesTest, RunARowsReplay) {
    replay("phases a", {{Start0, 1.0f, "Start(0)"}, {Pause, 1.0f, "Pause"}, {StartCur, 1.0f, "Start(current) from pause"},
                        {Pause, 1.0f, "Pause again"}, {Stop, 1.0f, "Stop from pause"}, {Rate, 2.0f, "stopped SetRate(2)"},
                        {Rate, 2.0f, "stopped SetRate(2) again"}, {Rate, 1.0f, "stopped SetRate(1)"},
                        {Start0, 1.0f, "Start(0) again"}, {Stop, 1.0f, "Stop"}});
}
TEST_P(MfEvrRatePhasesTest, RunBRowsReplay) { replay("phases b", {{Start0, 1.0f, "Start(0)"}, {WaitEnd, 1.0f, "end"}}); }
TEST_P(MfEvrRatePhasesTest, RunCRowsReplay) { replay("phases c", {{Start0, 1.0f, "Start(0)"}, {Pause, 1.0f, "Pause"}}); }
TEST_P(MfEvrRatePhasesTest, RunDRowsReplay) { replay("phases d", {}); }

void MfEvrRatePhasesTest::replay(const std::string& tag, const std::vector<Step>& steps) {
    std::vector<std::string> got;
    {
        attach_video();
        const GuestAddr ao = out_ptr();
        ASSERT_EQ(mf_create_video_renderer_activate(mgr, marshaler, kVideoWindow, ao), S_OK_HR);
        const GuestAddr act = static_cast<GuestAddr>(rd_ptr(ao));
        RpCase c = rp_partial("v.mp4", act, 0);
        auto p = probe_presenter(true);
        p->answer_rates = true;
        GuestAddr o = out_ptr();
        ASSERT_EQ(mf_create_video_renderer(mgr, marshaler, put_guid(ms::IID_IMFMediaSink), o), S_OK_HR);
        const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(o));
        const GuestAddr vr = rqi(sink, ms::IID_IMFVideoRenderer);
        ASSERT_NE(vr, 0u);
        got.push_back(fmt("%s InitializeRenderer(NULL, probe presenter) -> %08x", tag.c_str(), call_slot(vr, 3, {0, p->pres})));
        const GuestAddr ss = out_call(sink, 7 /* GetStreamSinkByIndex */, {0});
        ASSERT_NE(ss, 0u);
        (void)set_output_object(c.topo, ss);
        flush_probe_log(*p, tag + " setup", got);
        {
            Sess s = make_session();
            current = &s;
            usize mk = s.types.size();
            got.push_back(fmt("%s SetTopology -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, c.topo})));
            ASSERT_TRUE(run_until(s, ms::kMESessionTopologyStatus, mk, true));
            quiet(s);
            flush_probe_log(*p, tag + " ready", got);
            for (const Step& st : steps) {
                const std::string row = tag + " " + st.name;
                mk = s.types.size();
                switch (st.op) {
                    case Start0:
                    case StartCur:
                        got.push_back(fmt("%s -> %08x", row.c_str(), st.op == Start0 ? start_i8(s, 0) : start_empty(s)));
                        EXPECT_TRUE(run_until(s, ms::kMESessionStarted, mk, true)) << row;
                        break;
                    case Pause:
                        got.push_back(fmt("%s -> %08x", row.c_str(), call_slot(s.cell, SPause, {})));
                        EXPECT_TRUE(run_until(s, ms::kMESessionPaused, mk, true)) << row;
                        break;
                    case Stop:
                        got.push_back(fmt("%s -> %08x", row.c_str(), call_slot(s.cell, SStop, {})));
                        EXPECT_TRUE(run_until(s, ms::kMESessionStopped, mk, true)) << row;
                        break;
                    case Rate: probe_set_rate(s, row, st.rate, got); break;
                    case WaitEnd:
                        if (!posted_within(s, ms::kMESessionEnded, mk, 75))
                            got.push_back(tag + " MESessionEnded: not posted within 15000 ms");
                        break;
                }
                // The probe's ss_settle(300): 300 ms of (virtual) time.
                for (int i = 0; i < 15; ++i) {
                    drain(s, true);
                    step();
                }
                quiet(s);
                flush_probe_log(*p, tag + " after " + st.name, got);
            }
            ss_flush(s, tag, got);
            ss_close(s, tag, got);
            flush_probe_log(*p, tag + " closed", got);
            current = nullptr;
            rel(s.cell);
            s.obj.reset();
        }
        (void)call_slot(sink, 11 /* Shutdown */, {});
        rel(ss);
        rel(vr);
        rel(sink);
        release_probe(*p);
        rp_free(c);
        rel(act);
        detach_video();
    }
    // The operations' rows and each phase's rate rows: the frame pulls and
    // the session's events follow the probe's real-time settles (the media
    // plays out within them on Windows) and are not this section's subject.
    auto subject = [](const std::vector<std::string>& rows) {
        std::vector<std::string> out;
        for (const auto& r : rate_last(rows)) {
            if (r.find(" call: ") != std::string::npos) {
                if (rate_row(r)) out.push_back(r);
            } else if (r.find(" calls: none") == std::string::npos && r.find(" event ") == std::string::npos) {
                out.push_back(r);
            }
        }
        return out;
    };
    std::vector<std::string> want;
    for (const auto& r : m6.section("EVR rate phases"))
        if (r.rfind(tag + " ", 0) == 0) want.push_back(r);
    expect_rows(subject(want), subject(got));
}

// == EVR end timing: a guest presenter that pulls every mixer frame and
// never presents; the session's MESessionEnded comes when the running
// clock passes the last sample's end (never while paused; at rate 2 and
// after a seek alike) and the presenter gets no MFVP_MESSAGE_ENDOFSTREAM.
// Every row but the clock calls / frame pulls (none are flushed) replayed.
class MfEvrEndTimingTest : public MfEvrHostedSessionTest {
protected:
    enum Mode { Run, Paused, Rate2, Seek };
    void replay(const std::string& tag, Mode mode);
    // The probe's ss_settle / MsgWait loops: @p n 20 ms steps of virtual time.
    void steps(Sess& s, int n) {
        for (int i = 0; i < n; ++i) {
            drain(s, true);
            step();
        }
        drain(s, true);
    }
};

void MfEvrEndTimingTest::replay(const std::string& tag, Mode mode) {
    constexpr i64 kDuration = 8000000;  // v.mp4's MF_PD_DURATION (recorded "[diag] duration=8000000")
    // Recorded on winoracle-gpu (240 Hz): the EVR's own rate limit (the probe
    // presenter has no IMFRateSupport here) lets SetRate(2) through.
    refresh_hz = 240;
    std::vector<std::string> got;
    {
        attach_video();
        const GuestAddr ao = out_ptr();
        ASSERT_EQ(mf_create_video_renderer_activate(mgr, marshaler, kVideoWindow, ao), S_OK_HR);
        const GuestAddr act = static_cast<GuestAddr>(rd_ptr(ao));
        RpCase c = rp_partial("v.mp4", act, 0);
        auto p = probe_presenter(true);
        GuestAddr o = out_ptr();
        ASSERT_EQ(mf_create_video_renderer(mgr, marshaler, put_guid(ms::IID_IMFMediaSink), o), S_OK_HR);
        const GuestAddr sink = static_cast<GuestAddr>(rd_ptr(o));
        const GuestAddr vr = rqi(sink, ms::IID_IMFVideoRenderer);
        ASSERT_NE(vr, 0u);
        got.push_back(fmt("%s InitializeRenderer(NULL, probe presenter) -> %08x", tag.c_str(), call_slot(vr, 3, {0, p->pres})));
        const GuestAddr ss = out_call(sink, 7 /* GetStreamSinkByIndex */, {0});
        ASSERT_NE(ss, 0u);
        (void)set_output_object(c.topo, ss);
        {
            Sess s = make_session();
            current = &s;
            usize mk = s.types.size();
            got.push_back(fmt("%s SetTopology -> %08x", tag.c_str(), call_slot(s.cell, SSetTopology, {0, c.topo})));
            ASSERT_TRUE(run_until(s, ms::kMESessionTopologyStatus, mk, true));
            quiet(s);
            u32 h = 0;
            const GuestAddr clk = out_call(s.cell, SGetClock, {}, &h);
            const GuestAddr pc = clk ? rqi(clk, ms::IID_IMFPresentationClock) : 0;
            ASSERT_NE(pc, 0u);
            const GuestAddr tp = alloc(8);
            auto clock_now = [&](i64& out) {
                (void)marshaler.write_u64(tp, 0);
                if (call_slot(pc, 10 /* GetTime */, {tp}) == S_OK_HR && rd64(tp) != 0) out = static_cast<i64>(rd64(tp));
            };
            if (mode == Rate2) probe_set_rate(s, tag, 2.0f, got);
            mk = s.types.size();
            if (mode == Seek) got.push_back(fmt("%s Start(duration - 300 ms) -> %08x", tag.c_str(), start_i8(s, kDuration - 3000000)));
            else got.push_back(fmt("%s Start(0) -> %08x", tag.c_str(), start_i8(s, 0)));
            EXPECT_TRUE(run_until(s, ms::kMESessionStarted, mk, true));
            if (mode == Paused) {
                steps(s, 8);  // ss_settle(150)
                // ... within which, on Windows, the source has delivered the
                // whole clip (the probe presenter pulls every frame at once):
                // real time for the decoder, the virtual clock held.
                EXPECT_TRUE(wait_still(s, ms::kMEEndOfPresentation, mk)) << p->outputs << "\n" << s.obj->debug_state();
                usize pm = s.types.size();
                got.push_back(fmt("%s Pause -> %08x", tag.c_str(), call_slot(s.cell, SPause, {})));
                EXPECT_TRUE(wait_still(s, ms::kMESessionPaused, pm));
                steps(s, static_cast<int>(kDuration / 200000) + 50);  // ss_settle(duration + 1000 ms)
                got.push_back(tag + " ended while paused: " + (seen(s, ms::kMESessionEnded, mk) ? "yes" : "no"));
                got.push_back(tag + " presenter ENDOFSTREAM while paused: " + (p->eos_seen ? "yes" : "no"));
                pm = s.types.size();
                got.push_back(fmt("%s Start(current) -> %08x", tag.c_str(), start_empty(s)));
                EXPECT_TRUE(run_until(s, ms::kMESessionStarted, pm, true));
            }
            // ret_wait_end: the last clock time read before MESessionEnded.
            i64 before = 0;
            bool ended = false;
            for (int i = 0; i < 440 && !ended; ++i) {
                drain(s, true);
                if (seen(s, ms::kMESessionEnded, mk)) {
                    ended = true;
                    break;
                }
                clock_now(before);
                step();
            }
            got.push_back(tag + " ended: " + (ended ? "yes" : "no"));
            got.push_back(tag + " presenter ENDOFSTREAM: " + (p->eos_seen ? "yes" : "no"));
            got.push_back(tag + " mixer outputs: " + (p->outputs > 0 ? "some" : "none"));
            if (ended) {
                const i64 last_end = p->last_out + p->last_dur;
                got.push_back(tag + " clock before end past last sample start: " + (before > p->last_out ? "yes" : "no"));
                got.push_back(tag + " clock before end within 100 ms of last sample end: " +
                              (before - last_end <= 1000000 ? "yes" : "no"));
                // The rule itself, exactly (virtual time has no timer tick):
                // the step that saw the end was the first at or past it.
                EXPECT_LT(before, last_end) << tag;
                EXPECT_GT(before + 200000, last_end) << tag;
            }
            steps(s, 10);  // ss_settle(200)
            quiet(s);
            ss_flush(s, tag, got);
            ss_close(s, tag, got);
            rel(pc);
            rel(clk);
            current = nullptr;
            rel(s.cell);
            s.obj.reset();
        }
        (void)call_slot(sink, 11 /* Shutdown */, {});
        rel(ss);
        rel(vr);
        rel(sink);
        release_probe(*p);
        rp_free(c);
        rel(act);
        detach_video();
    }
    std::vector<std::string> want;
    for (const auto& r : m6.section("EVR end timing"))
        if (r.rfind(tag + " ", 0) == 0) want.push_back(r);
    expect_rows(want, got);
}

TEST_P(MfEvrEndTimingTest, RunRowsReplay) { replay("end run", Run); }
TEST_P(MfEvrEndTimingTest, PausedRowsReplay) { replay("end paused", Paused); }
TEST_P(MfEvrEndTimingTest, Rate2RowsReplay) { replay("end rate 2", Rate2); }
TEST_P(MfEvrEndTimingTest, SeekRowsReplay) { replay("end seek", Seek); }

INSTANTIATE_TEST_SUITE_P(Abi, MfEvrHostedSessionTest, ::testing::Values(true, false),
                         [](const ::testing::TestParamInfo<bool>& i) { return bits_name(i); });
INSTANTIATE_TEST_SUITE_P(Abi, MfEvrRatePhasesTest, ::testing::Values(true, false),
                         [](const ::testing::TestParamInfo<bool>& i) { return bits_name(i); });
INSTANTIATE_TEST_SUITE_P(Abi, MfEvrEndTimingTest, ::testing::Values(true, false),
                         [](const ::testing::TestParamInfo<bool>& i) { return bits_name(i); });

INSTANTIATE_TEST_SUITE_P(Abi, MfEvrSessionTest, ::testing::Values(true, false),
                         [](const ::testing::TestParamInfo<bool>& i) { return bits_name(i); });

INSTANTIATE_TEST_SUITE_P(Abi, MfSarSessionTest, ::testing::Values(true, false),
                         [](const ::testing::TestParamInfo<bool>& i) { return bits_name(i); });

}  // namespace
}  // namespace vitreo::winapi::mfsessiontest
