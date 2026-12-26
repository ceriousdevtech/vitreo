// SPDX-License-Identifier: LGPL-2.1-only
//
// The movie-player route, replayed against
// tests/oracle_data/mf_m7_probe{64,32}.expected "== M7 movie player" ("player
// grabbers av.mp4 NV12"): MFStartup, MFCreateMediaSession(NULL) from the
// registered mf.dll, the source resolver's media source over av.mp4, one
// grabber per stream (NV12 video, PCM audio), SetTopology, Start, play to
// MEEndOfPresentation, Stop, Close, both Shutdowns, MFShutdown, then
// MFStartup again and MFTEnumEx for the H.264 decoder. Session events are
// compared in arrival order; MESessionStreamSinkFormat- Changed arrives from
// a stream sink's thread and is compared by count (the M6 session replays'
// rule). Time is virtual (the fixture's stepped clock).
#include "mf_session_test_fixture.hpp"

#include "winapi/media/mf_bring_up.hpp"
#include "winapi/media/mf_modules.hpp"
#include "winapi/media/mfplat/mf_activate.hpp"
#include "winapi/media/mfplat/mf_transform_types.hpp"

#include <map>
#include <regex>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mfsessiontest;

namespace {

constexpr u32 kMfVersion = 0x20070;

class MfM7MoviePlayer : public MfSessionTest {
protected:
    void load_modules() {
        for (auto& mod : create_media_foundation_modules(mgr, true)) modules[mod.dll] = std::move(mod.exports);
        bring_up_media_foundation(mgr, *mgr.services().registry, true);
    }
    u32 call32(const std::string& dll, const std::string& name, const std::vector<u64>& args) {
        for (auto& e : modules.at(dll).entries) {
            if (e.name != name) continue;
            place_args_on(cpu, args);
            e.handler(marshaler);
            return static_cast<u32>(cpu.gpr.rax);
        }
        ADD_FAILURE() << "no export " << dll << "!" << name;
        return 0xDEADBEEF;
    }
    /// The recorded event rows of @p tag in the fixture's notation.
    std::vector<std::string> recorded_events(const std::string& tag, u32& format_changed,
                                             const char* file = "mf_m7_probe") {
        std::vector<std::string> out;
        format_changed = 0;
        const std::regex topo(" topostatus=([0-9]+)$");
        for (const auto& l : Recording::load(file, is64 ? 64 : 32).section("M7 movie player")) {
            const std::string p = tag + " event ";
            if (l.rfind(p, 0) != 0) continue;
            std::string row = "event " + l.substr(p.size());
            if (row.rfind("event MESessionStreamSinkFormatChanged", 0) == 0) {
                ++format_changed;
                continue;
            }
            std::smatch m;
            if (std::regex_search(row, m, topo))
                row = row.substr(0, m.position(0)) + " " + topo_status_name(static_cast<u32>(std::stoul(m[1].str())));
            out.push_back(row);
        }
        return out;
    }
    std::string grabber_row(FakeGrabberCallback& g) {
        std::lock_guard<std::mutex> lock(g.mu);
        long long first = -1, last = -1;
        for (const auto& a : g.sample_args) {
            const long long t = is64 ? static_cast<long long>(a[3]) : static_cast<long long>((a[3] & 0xFFFFFFFFull) | (a[4] << 32));
            if (first < 0) first = t;
            last = t;
        }
        return fmt("samples=%zu first=%lld last=%lld", g.sample_args.size(), first, last);
    }
    std::map<std::string, DllExports> modules;
};

TEST_P(MfM7MoviePlayer, MoviePlayerLoadsAndPlays) {
    const std::string tag = "player grabbers av.mp4 NV12";
    const Recording rec = Recording::load("mf_m7_probe", is64 ? 64 : 32);
    load_modules();
    const usize baseline = mgr.live_object_count();
    ASSERT_EQ(call32("mfplat.dll", "MFStartup", {kMfVersion, 0}), 0u);
    Sess s;
    {
        const GuestAddr o = out_ptr();
        ASSERT_EQ(call32("mf.dll", "MFCreateMediaSession", {0, o}), 0u);  // recorded "MFCreateMediaSession(NULL) -> 00000000 set"
        s.cell = static_cast<GuestAddr>(rd_ptr(o));
        s.obj = mgr.table().find_as<MfMediaSessionObject>(s.cell);
        ASSERT_TRUE(s.obj);
    }
    current = &s;
    const GuestAddr pcm = ptype(MFMediaType_Audio, MFAudioFormat_PCM);
    Case c = open_case("av.mp4", nv12, pcm);
    ASSERT_EQ(c.b.size(), 2u);
    EXPECT_EQ(call_slot(s.cell, SSetTopology, {0, c.topo}), 0u);
    ASSERT_TRUE(run_until(s, ms::kMESessionTopologyStatus, 0, false));
    EXPECT_EQ(start_empty(s), 0u);
    ASSERT_TRUE(run_until(s, ms::kMESessionStarted, 0, false));
    ASSERT_TRUE(run_until(s, ms::kMEEndOfPresentation, 0, false));
    // The probe slept 200 ms (real time) before reading the grabbers and
    // calling Stop: the same 200 ms of virtual time here.
    for (int i = 0; i < 10; ++i) {
        drain(s, false);
        step();
    }
    std::string video, audio;
    for (auto& br : c.b) (br.video ? video : audio) = grabber_row(*br.g);
    EXPECT_EQ(call_slot(s.cell, SStop, {}), 0u);
    ASSERT_TRUE(run_until(s, ms::kMESessionStopped, 0, false));
    EXPECT_EQ(call_slot(s.cell, SClose, {}), 0u);
    ASSERT_TRUE(run_until(s, ms::kMESessionClosed, 0, false));
    settle(s, false);
    u32 want_changed = 0;
    // The probe prints the event and its status only (no caps values).
    std::vector<std::string> got_rows;
    for (const auto& r : s.rows) got_rows.push_back(r.substr(0, r.find(" caps=")));
    EXPECT_EQ(got_rows, recorded_events(tag, want_changed));
    EXPECT_EQ(s.format_changed, want_changed);
    // "video grabber: samples=24 first=666666 last=8333332", "audio grabber: samples=63 first=0 last=13226666".
    auto fact = [&](const char* which) {
        std::string f = rec.fact(tag + " " + which + " grabber: ");
        return f.substr(0, f.find(" clock_start"));
    };
    EXPECT_EQ(video, fact("video"));
    EXPECT_EQ(audio, fact("audio"));
    EXPECT_EQ(call_slot(c.src, SrcShutdown, {}), 0u);   // "source Shutdown -> 00000000"
    EXPECT_EQ(call_slot(s.cell, SShutdown, {}), 0u);    // "session Shutdown -> 00000000"
    for (auto& br : c.b) (void)call_slot(br.act, 34, {});  // IMFActivate::ShutdownObject
    current = nullptr;
    free_case(c);
    rel(pcm);
    rel(s.cell);
    EXPECT_EQ(call32("mfplat.dll", "MFShutdown", {}), 0u);
    // The restart: "MFTEnumEx(VIDEO_DECODER, SYNC|ASYNC|HARDWARE|SORTANDFILTER, H264) after restart -> 00000000 1",
    // "first activate: ... clsid=CLSID_CMSH264DecoderMFT hardware=0".
    ASSERT_EQ(call32("mfplat.dll", "MFStartup", {kMfVersion, 0}), 0u);
    {
        const GuestAddr in = put_bytes(mft_types_to_blob({{mft::MFMediaType_Video, mft::MFVideoFormat_H264}}));
        const GuestAddr ppp = out_ptr(), pn = alloc(4);
        std::vector<u64> args;
        if (is64) {
            args.push_back(put_guid(mft::MFT_CATEGORY_VIDEO_DECODER));
        } else {
            u32 w[4];
            std::memcpy(w, &mft::MFT_CATEGORY_VIDEO_DECODER, 16);
            for (u32 v : w) args.push_back(v);
        }
        for (u64 v : {u64{0x1 | 0x2 | 0x4 | 0x40}, u64{in}, u64{0}, u64{ppp}, u64{pn}}) args.push_back(v);
        const auto want = rec.row("MFTEnumEx(VIDEO_DECODER, SYNC|ASYNC|HARDWARE|SORTANDFILTER, H264) after restart");
        EXPECT_EQ(call32("mfplat.dll", "MFTEnumEx", args), want.hr);
        EXPECT_EQ(std::to_string(rd32(pn)), want.rest);
        const GuestAddr arr = static_cast<GuestAddr>(rd_ptr(ppp));
        for (u32 i = 0; arr && i < rd32(pn); ++i) {
            const GuestAddr a = static_cast<GuestAddr>(rd_ptr(arr + i * ptr_size()));
            if (i == 0) {
                auto obj = mgr.table().find_as<MfActivateObject>(a);
                ASSERT_TRUE(obj);
                EXPECT_EQ(obj->registration().clsid, mft::CLSID_CMSH264DecoderMFT);
            }
            rel(a);
        }
        if (arr) mgr.services().task_free(arr);
    }
    EXPECT_EQ(call32("mfplat.dll", "MFShutdown", {}), 0u);
    EXPECT_LE(mgr.live_object_count(), baseline);
}

// "player grabbers v.mp4 RGB32" / "av.mp4 RGB32" / "sized av.mp4 RGB32":
// a video grabber typed RGB32 makes the topology loader insert the H.264
// decoder and the colour converter; on Windows the session then raises
// MEError MF_E_INVALIDMEDIATYPE after MESessionStarted, the video grabber
// gets no sample. Replayed here: every event (after MEError no capability
// change; Stop answers MESessionStopped c00d36e6, Close MESessionStopped
// S_OK; Vitreo's close then completes, decision 2) and the video grabber.
// Not replayed yet: the audio grabber of av.mp4 has 10
// samples (first 0, last 1920000) on Windows, where Vitreo stops pulling
// audio at the failure and has none.
TEST_P(MfM7MoviePlayer, Rgb32GrabberSessionsEndAsRecorded) {
    // The "player sar" variants (mf_m7_gpu_probe, winoracle-gpu): the audio
    // stream into the streaming audio renderer instead of a grabber.
    FakeAudioDevice device;
    mgr.services().audio_endpoint = [](MfPlatServices::AudioEndpoint& ep) {
        ep.id = u"Vitreo.Test.Render";
        ep.mix.sample_rate = 48000;
        ep.mix.channels = 2;
        ep.mix.bits_per_sample = 32;
        ep.mix.float_samples = true;
        ep.mix.channel_mask = 0x3;
        return true;
    };
    mgr.services().audio_renderer = [&device] { return &device; };
    struct Variant { std::string tag, file; bool sized, sar; };
    for (const Variant& v : {Variant{"player grabbers v.mp4 RGB32", "v.mp4", false, false},
                             Variant{"player grabbers av.mp4 RGB32", "av.mp4", false, false},
                             Variant{"player grabbers sized av.mp4 RGB32", "av.mp4", true, false},
                             Variant{"player sar av.mp4 RGB32", "av.mp4", false, true},
                             Variant{"player sar sized av.mp4 RGB32", "av.mp4", true, true}}) {
        SCOPED_TRACE(v.tag);
        const char* rec_file = v.sar ? "mf_m7_gpu_probe" : "mf_m7_probe";
        const Recording rec = Recording::load(rec_file, is64 ? 64 : 32);
        load_modules();
        ASSERT_EQ(call32("mfplat.dll", "MFStartup", {kMfVersion, 0}), 0u);
        Sess s;
        {
            const GuestAddr o = out_ptr();
            ASSERT_EQ(call32("mf.dll", "MFCreateMediaSession", {0, o}), 0u);
            s.cell = static_cast<GuestAddr>(rd_ptr(o));
            s.obj = mgr.table().find_as<MfMediaSessionObject>(s.cell);
            ASSERT_TRUE(s.obj);
        }
        current = &s;
        const GuestAddr rgb = ptype(MFMediaType_Video, mft::MFVideoFormat_RGB32);
        if (v.sized)
            mgr.table().find_as<MfMediaTypeObject>(rgb)->attrs.set_u64(marshaler, mfguid::MF_MT_FRAME_SIZE, (176ull << 32) | 144);
        const GuestAddr pcm = ptype(MFMediaType_Audio, MFAudioFormat_PCM);
        GuestAddr sar_act = 0;
        if (v.sar) {
            const GuestAddr ao = out_ptr();
            ASSERT_EQ(call32("mf.dll", "MFCreateAudioRendererActivate", {ao}), 0u);
            sar_act = static_cast<GuestAddr>(rd_ptr(ao));
        }
        Case c = open_case(v.file, rgb, pcm, sar_act);
        if (sar_act) rel(sar_act);
        EXPECT_EQ(call_slot(s.cell, SSetTopology, {0, c.topo}), 0u);
        ASSERT_TRUE(run_until(s, ms::kMESessionTopologyStatus, 0, false));
        EXPECT_EQ(start_empty(s), 0u);
        ASSERT_TRUE(run_until(s, ms::kMESessionStarted, 0, false));
        ASSERT_TRUE(run_until(s, ms::kMEError, 0, false));
        for (int i = 0; i < 10; ++i) {
            drain(s, false);
            step();
        }
        std::string video, audio = "samples=0 first=-1 last=-1";
        for (auto& br : c.b) (br.video ? video : audio) = grabber_row(*br.g);
        EXPECT_EQ(call_slot(s.cell, SStop, {}), 0u);
        ASSERT_TRUE(run_until(s, ms::kMESessionStopped, 0, false));
        EXPECT_EQ(call_slot(s.cell, SClose, {}), 0u);
        settle(s, false);
        u32 want_changed = 0;
        std::vector<std::string> got_rows;
        for (const auto& r : s.rows) got_rows.push_back(r.substr(0, r.find(" caps=")));
        // Vitreo's close completes (decision 2): the capability change and
        // MESessionClosed Windows never raises (recorded "events to
        // MESessionClosed -> 80070102") end the list.
        ASSERT_GE(got_rows.size(), 2u);
        EXPECT_EQ(got_rows[got_rows.size() - 2], "event MESessionCapabilitiesChanged -> 00000000");
        EXPECT_EQ(got_rows.back(), "event MESessionClosed -> 00000000");
        got_rows.resize(got_rows.size() - 2);
        EXPECT_EQ(got_rows, recorded_events(v.tag, want_changed, rec_file));
        EXPECT_EQ(want_changed, 0u);
        auto fact = [&](const char* which) {
            std::string f = rec.fact(v.tag + " " + which + " grabber: ");
            return f.substr(0, f.find(" clock_start"));
        };
        EXPECT_EQ(video, fact("video"));
        if (!v.sar && std::string(v.file) == "av.mp4") {
            // "audio grabber: samples=10 first=0 last=1920000": the audio
            // branch streams on after the video branch failed (how many
            // samples arrive before the Stop is timing, not pinned).
            const std::string want = fact("audio");
            ASSERT_EQ(want.rfind("samples=10 first=0 ", 0), 0u) << want;
            unsigned n = 0;
            long long first = -1;
            ASSERT_EQ(std::sscanf(audio.c_str(), "samples=%u first=%lld", &n, &first), 2) << audio;
            EXPECT_GT(n, 0u) << audio;
            EXPECT_EQ(first, 0) << audio;
        }
        EXPECT_EQ(call_slot(c.src, SrcShutdown, {}), 0u);
        EXPECT_EQ(call_slot(s.cell, SShutdown, {}), 0u);
        for (auto& br : c.b) (void)call_slot(br.act, 34, {});
        current = nullptr;
        free_case(c);
        rel(pcm);
        rel(rgb);
        rel(s.cell);
        EXPECT_EQ(call32("mfplat.dll", "MFShutdown", {}), 0u);
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, MfM7MoviePlayer, ::testing::Values(false, true),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

}  // namespace
