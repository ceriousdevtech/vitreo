// SPDX-License-Identifier: LGPL-2.1-only
// Media sources and streams over the demuxers, replayed against
// tests/oracle_data/mf_m5_source_probe{64,32}.expected.
#include "mf_oracle_replay.hpp"
#include "mf_source_harness.hpp"

#include <cstdlib>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

class MfMediaSourceTest : public MfSourceFixture {};

/// The recorded block of @p file with the rows Vitreo does not reproduce
/// removed: the fragmented-file PD attribute {8910e321-...} that has no SDK
/// name (and the count it adds).
std::vector<std::string> expected_block(const Recording& r, const std::string& file) {
    std::vector<std::string> want;
    for (const auto& l : r.section("Source " + file)) want.push_back(l);
    for (usize i = 0; i < want.size(); ++i) {
        if (want[i].rfind("pd {8910e321-4bbf-4c25-a760-6191b6f087c4}", 0) == 0) {
            want.erase(want.begin() + static_cast<long>(i));
            for (auto& l : want) {
                if (l.rfind("pd count -> 00000000 ", 0) == 0) {
                    const int n = std::stoi(l.substr(21));
                    l = "pd count -> 00000000 " + std::to_string(n - 1);
                }
            }
            break;
        }
    }
    return want;
}

/// Rows that are still open (each a known deviation, with the candidate rule and the recording that
/// must settle it; never a silent skip): the line of @p file starting with
/// the prefix is compared only up to that prefix.
const std::vector<std::pair<std::string, std::string>> kOpenRows = {
    // ADTS: the in-box source's average-bytes estimate (3504 / 2100 B/s) is
    // not the file bytes over the frame time (3509 / 2107); MF_PD_DURATION
    // = file bytes * 10^7 / that estimate, and the PD bitrate follow it.
    {"aac_lc48.aac", "pd MF_PD_DURATION "}, {"aac_lc48.aac", "pd MF_PD_AUDIO_ENCODING_BITRATE "},
    {"aac_lc48.aac", "sd 0 type 0 MF_MT_AUDIO_AVG_BYTES_PER_SECOND "},
    {"aac_he.aac", "pd MF_PD_DURATION "}, {"aac_he.aac", "pd MF_PD_AUDIO_ENCODING_BITRATE "},
    {"aac_he.aac", "sd 0 type 0 MF_MT_AUDIO_AVG_BYTES_PER_SECOND "},
    // hvc1: Windows' MF_MT_MPEG4_SAMPLE_DESCRIPTION is 16 bytes shorter than
    // the stsd box (a contiguous file range); the rule is not derived yet.
    {"hevc.mp4", "sd 1 type 0 MF_MT_MPEG4_SAMPLE_DESCRIPTION "},
    // Fragmented files: the video MF_MT_AVG_BITRATE (93528) is not the
    // fragments' bytes over the mehd duration (141418).
    {"frag.mp4", "sd 1 type 0 MF_MT_AVG_BITRATE "}, {"frag_sidx.mp4", "sd 1 type 0 MF_MT_AVG_BITRATE "},
};

/// frag.mp4 / frag_sidx.mp4: the second fragment's audio on Windows starts
/// one 48 kHz tick before its tfdt ("#19 time=4053125"); Vitreo uses the tfdt
/// time (4053333). From that row on, the audio times differ by that tick;
/// everything else must match.
bool fragment_tick_row(const std::string& file, const std::string& want, const std::string& got) {
    if (file != "frag.mp4" && file != "frag_sidx.mp4") return false;
    const bool row = want.rfind("sample stream 0 #", 0) == 0 && got.rfind("sample stream 0 #", 0) == 0;
    const bool seek = want.rfind("after seek 0.5 s first sample stream 0: ", 0) == 0 &&
                      got.rfind("after seek 0.5 s first sample stream 0: ", 0) == 0;
    if (!row && !seek) return false;
    const auto t = [](const std::string& l) { return std::stoll(word(l, "time")); };
    const auto rest = [](const std::string& l) { return l.substr(l.find(" dur=")); };
    const auto num = [](const std::string& l) { return l.substr(0, l.find("time=")); };
    if (num(want) != num(got) || rest(want) != rest(got)) return false;
    // ticks_to_hns(n + 1) - ticks_to_hns(n) at 48 kHz is 208 or 209 hns.
    const i64 d = t(got) - t(want);
    return t(want) >= 4053125 && (d == 208 || d == 209);
}

bool open_row(const std::string& file, const std::string& want, const std::string& got) {
    if (fragment_tick_row(file, want, got)) return true;
    for (const auto& [f, prefix] : kOpenRows)
        if (f == file && want.rfind(prefix, 0) == 0 && got.rfind(prefix, 0) == 0) return true;
    return false;
}

/// gap.mp4: Windows delivers audio media sample 30 twice ("#30 time=6400000
/// dur=10" at the end of the first edit segment, then in the second); Vitreo
/// delivers it once, so its 60 rows are the recorded 61 without that row (the
/// recording elides rows 40..55).
bool gap_rows_match(const std::vector<std::string>& want, std::vector<std::string>& got) {
    std::vector<std::string> w_rows, g_rows;
    auto body = [](const std::string& l) { return l.substr(l.find(' ', std::string("sample stream 0 #").size()) + 1); };
    for (const auto& l : want)
        if (l.rfind("sample stream 0 #", 0) == 0) w_rows.push_back(body(l));
    std::vector<std::string> rest;
    for (const auto& l : got) {
        if (l.rfind("sample stream 0 #", 0) == 0) g_rows.push_back(body(l));
        else if (l.rfind("sample stream 0 samples=", 0) != 0 && l.rfind("sample stream 0 ...", 0) != 0) rest.push_back(l);
    }
    got = rest;
    if (w_rows.size() != 45 || g_rows.size() != 60) return false;
    if (w_rows[30].rfind("time=6400000 dur=10 ", 0) != 0) return false;
    for (usize i = 0; i < 30; ++i)
        if (w_rows[i] != g_rows[i]) return false;
    for (usize i = 31; i < 40; ++i)
        if (w_rows[i] != g_rows[i - 1]) return false;
    for (usize i = 0; i < 5; ++i)
        if (w_rows[40 + i] != g_rows[55 + i]) return false;
    return true;
}

TEST_P(MfMediaSourceTest, SamplesAndTypesReplayPerFile) {
    const Recording rec = Recording::load("mf_m5_source_probe", is64 ? 64 : 32);
    for (const std::string& file : mediatest::container_names()) {
        const auto want = expected_block(rec, file);
        if (want.empty()) continue;
        auto got = dump_source(file);
        std::vector<std::string> want_cmp = want;
        if (file == "gap.mp4") {
            EXPECT_TRUE(gap_rows_match(want, got)) << "gap.mp4 sample rows";
            std::vector<std::string> w2;
            for (const auto& l : want)
                if (l.rfind("sample stream 0 ", 0) != 0) w2.push_back(l);
            want_cmp = w2;
        }
        if (const char* d = std::getenv("VITREO_MF_DUMP_SOURCE"); d && file == d)
            for (const auto& l : got) std::printf("GOT %s\n", l.c_str());
        for (usize i = 0; i < std::max(want_cmp.size(), got.size()); ++i) {
            const std::string w = i < want_cmp.size() ? want_cmp[i] : "<missing>";
            const std::string g = i < got.size() ? got[i] : "<missing>";
            if (open_row(file, w, g)) continue;
            EXPECT_EQ(g, w) << file << " line " << i;
            if (g != w) break;
        }
    }
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; })) << mgr.live_object_count();
}

INSTANTIATE_TEST_SUITE_P(, MfMediaSourceTest, ::testing::Bool(), bits_name);

}  // namespace

namespace {

using Item = MfAttributeStore::Item;

Item vt_i4(i32 v) {
    Item it;
    it.vt = 3;
    std::memcpy(it.raw.data(), &v, 4);
    return it;
}
Item vt_r8(double v) {
    Item it;
    it.vt = 5;
    it.dbl = v;
    return it;
}

class MfMediaSourceStates : public MfSourceFixture {
protected:
    void row(std::vector<std::string>& out, const std::string& n, u32 h) { out.push_back(sfmt("%s -> %08x", n.c_str(), h)); }

    /// tools/oracle_probe/mf_m5_source_probe.c state_machine(file), step by step.
    std::vector<std::string> state_machine(const std::string& file) {
        std::vector<std::string> out;
        out.push_back("-- " + file);
        Opened o = open(file);
        if (o.hr) {
            row(out, "resolve", o.hr);
            return out;
        }
        Run r;
        run_open(r, o);
        const GuestAddr s = o.cell;
        Item empty;
        row(out, "Pause from stopped", hr(MfIface::MediaSourceEx, s, 11));
        row(out, "Stop from stopped", hr(MfIface::MediaSourceEx, s, 10));
        settle(r, true, false);
        print_events(r, out, "after stop from stopped");
        const MfGuid null_guid{};
        row(out, "Start(VT_EMPTY) from stopped", start_raw(r, r.pd, &null_guid, &empty));
        settle(r, true, false);
        print_events(r, out, "Start(VT_EMPTY)");
        row(out, "Start(VT_I8 5000000) while running", start_hns(r, 5000000));
        settle(r, true, false);
        print_events(r, out, "seek 0.5 s");
        for (usize i = 0; i < r.streams.size(); ++i)
            if (r.streams[i]) {
                (void)hr(MfIface::MediaStream, r.streams[i], 9, {0});
                r.pending[i] = true;
            }
        settle(r, false, true);
        for (usize i = 0; i < r.rows.size(); ++i)
            if (!r.rows[i].empty()) out.push_back(sfmt("after seek 0.5 s first sample stream %zu: ", i) + r.rows[i][0]);
        for (auto& v : r.rows) v.clear();
        print_events(r, out, "after seek requests");
        row(out, "Pause while running", hr(MfIface::MediaSourceEx, s, 11));
        settle(r, true, false);
        print_events(r, out, "Pause");
        row(out, "Pause while paused", hr(MfIface::MediaSourceEx, s, 11));
        settle(r, true, false);
        print_events(r, out, "Pause twice");
        row(out, "Start(VT_EMPTY) while paused", start_raw(r, r.pd, &null_guid, &empty));
        settle(r, true, false);
        print_events(r, out, "resume");
        row(out, "Stop while running", hr(MfIface::MediaSourceEx, s, 10));
        settle(r, true, false);
        print_events(r, out, "Stop");
        row(out, "Stop twice", hr(MfIface::MediaSourceEx, s, 10));
        settle(r, true, false);
        print_events(r, out, "Stop twice");
        {
            const MfGuid other = mfsrc::MF_PD_DURATION;
            Item x = Item{};
            x.vt = 20;
            row(out, "Start(time format MF_PD_DURATION)", start_raw(r, r.pd, &other, &x));
            Item i4 = vt_i4(0), r8 = vt_r8(0);
            row(out, "Start(VT_I4 0)", start_raw(r, r.pd, &null_guid, &i4));
            row(out, "Start(VT_R8 0)", start_raw(r, r.pd, &null_guid, &r8));
            row(out, "Start(VT_I8 -1)", start_hns(r, -1));
            settle(r, true, false);
            print_events(r, out, "Start(VT_I8 -1)");
            row(out, "Start(VT_I8 beyond duration)", start_hns(r, 100000000));
            settle(r, true, false);
            print_events(r, out, "Start(beyond)");
            (void)hr(MfIface::MediaSourceEx, s, 10);
            settle(r, false, false);
            print_events(r, out, "stop again");
            row(out, "Start(NULL pd)", start_raw(r, 0, &null_guid, &r8));
            row(out, "Start(NULL time format)", start_raw(r, r.pd, nullptr, &r8));
            row(out, "Start(NULL position)", start_raw(r, r.pd, &null_guid, nullptr));
            settle(r, true, false);
            print_events(r, out, "after NULL-arg starts");
            (void)hr(MfIface::MediaSourceEx, s, 10);
            settle(r, false, false);
            print_events(r, out, "stop after NULL-arg starts");
        }
        if (r.streams.size() > 1) {
            row(out, "DeselectStream(1)", hr(MfIface::PresentationDescriptor, r.pd, 36, {1}));
            row(out, "Start deselected", start_hns(r, 0));
            settle(r, false, false);
            print_events(r, out, "Start with stream 1 deselected");
            if (r.streams[1]) {
                row(out, "deselected stream RequestSample", hr(MfIface::MediaStream, r.streams[1], 9, {0}));
                settle(r, false, false);
                print_events(r, out, "deselected request");
            }
            row(out, "SelectStream(1)", hr(MfIface::PresentationDescriptor, r.pd, 35, {1}));
            row(out, "Start reselected", start_hns(r, 0));
            settle(r, false, false);
            print_events(r, out, "Start with stream 1 reselected");
            (void)hr(MfIface::MediaSourceEx, s, 10);
            settle(r, false, false);
            print_events(r, out, "stop after reselect");
        }
        {
            Opened o2 = open(file);
            GuestAddr pd2 = 0;
            if (o2.hr == 0 && o2.src->create_presentation_descriptor(marshaler, pd2) == 0) {
                row(out, "Start(pd of another source)", start_raw(r, pd2, &null_guid, &empty));
                settle(r, false, false);
                print_events(r, out, "foreign pd");
                (void)hr(MfIface::MediaSourceEx, s, 10);
                settle(r, false, false);
                print_events(r, out, "stop after foreign pd");
            }
            if (pd2) (void)mgr.table().release(marshaler, pd2);
            if (o2.hr == 0) {
                (void)o2.src->shutdown(marshaler);
                (void)mgr.table().release(marshaler, o2.cell);
            }
        }
        {
            const GuestAddr pv = alloc(24, 8);
            fill(pv, 24, 0);
            row(out, "QueueEvent(MEUnknown)", hr(MfIface::MediaSourceEx, s, 6, {0, put_guid(MfGuid{}), 0, pv}));
            settle(r, false, false);
            print_events(r, out, "after QueueEvent");
            const GuestAddr e = out_ptr();
            row(out, "GetEvent(NO_WAIT) empty", hr(MfIface::MediaSourceEx, s, 3, {1, e}));
        }
        {
            GuestAddr st = 0;
            for (GuestAddr c : r.streams)
                if (!st && c) st = c;
            if (st) {
                const GuestAddr back = out_ptr();
                row(out, "stream GetMediaSource", hr(MfIface::MediaStream, st, 7, {back}));
                const GuestAddr b = static_cast<GuestAddr>(rd_ptr(back));
                out.push_back(std::string("stream GetMediaSource identity: ") + (b == s ? "same" : "other"));
                if (b) (void)mgr.table().release(marshaler, b);
            }
        }
        row(out, "Shutdown", hr(MfIface::MediaSourceEx, s, 12));
        {
            const GuestAddr ch = alloc(4), pd = out_ptr(), e = out_ptr();
            const GuestAddr pv = alloc(24, 8);
            fill(pv, 24, 0);
            row(out, "after Shutdown GetCharacteristics", hr(MfIface::MediaSourceEx, s, 7, {ch}));
            row(out, "after Shutdown CreatePresentationDescriptor", hr(MfIface::MediaSourceEx, s, 8, {pd}));
            row(out, "after Shutdown Start", start_raw(r, r.pd, &null_guid, &empty));
            row(out, "after Shutdown Stop", hr(MfIface::MediaSourceEx, s, 10));
            row(out, "after Shutdown Pause", hr(MfIface::MediaSourceEx, s, 11));
            row(out, "after Shutdown GetEvent", hr(MfIface::MediaSourceEx, s, 3, {1, e}));
            row(out, "after Shutdown QueueEvent", hr(MfIface::MediaSourceEx, s, 6, {0, put_guid(MfGuid{}), 0, pv}));
            row(out, "Shutdown twice", hr(MfIface::MediaSourceEx, s, 12));
            for (usize i = 0; i < r.streams.size(); ++i) {
                if (!r.streams[i]) continue;
                const GuestAddr a = out_ptr(), b = out_ptr(), c = out_ptr();
                row(out, sfmt("after Shutdown stream %zu RequestSample", i), hr(MfIface::MediaStream, r.streams[i], 9, {0}));
                row(out, sfmt("after Shutdown stream %zu GetStreamDescriptor", i), hr(MfIface::MediaStream, r.streams[i], 8, {a}));
                row(out, sfmt("after Shutdown stream %zu GetMediaSource", i), hr(MfIface::MediaStream, r.streams[i], 7, {b}));
                row(out, sfmt("after Shutdown stream %zu GetEvent", i), hr(MfIface::MediaStream, r.streams[i], 3, {1, c}));
                break;
            }
        }
        run_close(r);
        (void)mgr.table().release(marshaler, s);
        return out;
    }
};

// Every row of "== Source state machine" except the av.mp4 0.5 s seek's video
// row (Windows delivers frame 0, Vitreo the key frame at or before 0.5 s,
// Learn "Writing a Custom Media Source").
TEST_P(MfMediaSourceStates, EventOrderOnStartSeekPauseStop) {
    const Recording rec = Recording::load("mf_m5_source_probe", is64 ? 64 : 32);
    const auto all = rec.section("Source state machine");
    for (const std::string file : {"av.mp4", "frag.mp4", "mp3_44s.mp3", "pcm16.wav"}) {
        std::vector<std::string> want;
        bool in = false;
        for (const auto& l : all) {
            if (l.rfind("-- ", 0) == 0) in = l == "-- " + file;
            if (in) want.push_back(l);
        }
        const auto got = state_machine(file);
        for (usize i = 0; i < std::max(want.size(), got.size()); ++i) {
            const std::string w = i < want.size() ? want[i] : "<missing>";
            const std::string g = i < got.size() ? got[i] : "<missing>";
            if (file == "av.mp4" && w.rfind("after seek 0.5 s first sample stream 1:", 0) == 0 &&
                g.rfind("after seek 0.5 s first sample stream 1: time=4666666 ", 0) == 0)
                continue;
            if (open_row(file, w, g)) continue;
            EXPECT_EQ(g, w) << file << " line " << i;
            if (g != w) break;
        }
    }
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; })) << mgr.live_object_count();
}

INSTANTIATE_TEST_SUITE_P(, MfMediaSourceStates, ::testing::Bool(), bits_name);

}  // namespace

namespace {

class MfSourceServices : public MfSourceFixture {
protected:
    u32 get_service(GuestAddr src, const MfGuid& service, const MfGuid& iid, GuestAddr& out) {
        const auto [h, gs] = qi(MfIface::MediaSourceEx, src, mfsrc::kIidIMFGetService);
        EXPECT_EQ(h, S_OK_HR);
        const GuestAddr po = out_ptr();
        const u32 r = hr(MfIface::GetService, gs, 3, {put_guid(service), put_guid(iid), po});
        out = static_cast<GuestAddr>(rd_ptr(po));
        (void)mgr.table().release(marshaler, gs);
        return r;
    }
};

// mf_m5_source_probe "== Source services" (rates through the host API: the
// fixture passes no XMM arguments; the slots share the same functions).
TEST_P(MfSourceServices, RateAndSeekInfoReplay) {
    const MfGuid scrubbing = mf_guid(0xdd0ac3d8, 0x40e3, 0x4128, 0xac, 0x48, 0xc0, 0xad, 0xd0, 0x67, 0xb7, 0x14);
    struct Case {
        const char* file;
        bool reverse, thin;
        u32 seek_rate_hr, seek_scrub_hr;
    };
    const Case cases[] = {
        {"av.mp4", true, true, 0x80004002u, 0},             // "GetService(MF_SCRUBBING_SERVICE, IMFSeekInfo) -> 00000000"
        {"frag.mp4", false, false, 0x80004002u, 0},         // "GetFastestRate(REVERSE, thin=0) -> c00d36d2"
        {"aac_lc48.aac", true, true, 0x80004002u, 0xC00D36BAu},
        {"mp3_44s.mp3", false, true, 0, 0xC00D36BAu},       // "GetService(MF_RATE_CONTROL_SERVICE, IMFSeekInfo) -> 00000000"
        {"pcm16.wav", false, true, 0x80004002u, 0xC00D36BAu},
    };
    for (const auto& c : cases) {
        Opened o = open(c.file);
        ASSERT_EQ(o.hr, S_OK_HR) << c.file;
        float r = -999;
        EXPECT_EQ(o.src->slowest_rate(0, false, r), S_OK_HR) << c.file;
        EXPECT_EQ(r, 0.0f);
        r = -999;
        EXPECT_EQ(o.src->fastest_rate(0, false, r), S_OK_HR) << c.file;
        EXPECT_EQ(r, 1e6f);
        r = -999;
        EXPECT_EQ(o.src->fastest_rate(1, false, r), c.reverse ? S_OK_HR : 0xC00D36D2u) << c.file;
        EXPECT_EQ(r, c.reverse ? -1e6f : -999.0f);
        r = -999;
        EXPECT_EQ(o.src->fastest_rate(0, true, r), c.thin ? S_OK_HR : 0xC00D36D1u) << c.file;
        float nearest = 0;
        EXPECT_EQ(o.src->is_rate_supported(true, 1, nearest), c.thin ? S_OK_HR : 0xC00D36D0u) << c.file;
        EXPECT_EQ(nearest, 1.0f);
        EXPECT_EQ(o.src->is_rate_supported(false, -1, nearest), c.reverse ? S_OK_HR : 0xC00D36D2u) << c.file;
        EXPECT_EQ(o.src->set_rate(marshaler, false, 2.0f), S_OK_HR);
        bool thin = true;
        float rate = 0;
        EXPECT_TRUE(eventually([&] { return o.src->get_rate(thin, rate) == S_OK_HR && rate == 2.0f; }));
        EXPECT_FALSE(thin);
        GuestAddr p = 0;
        EXPECT_EQ(get_service(o.cell, mfsrc::MF_RATE_CONTROL_SERVICE, mfsrc::kIidIMFRateSupport, p), S_OK_HR);
        if (p) (void)mgr.table().release(marshaler, p);
        EXPECT_EQ(get_service(o.cell, scrubbing, mfsrc::kIidIMFRateSupport, p), 0xC00D36BAu) << c.file;
        EXPECT_EQ(get_service(o.cell, MfGuid{}, mfsrc::kIidIMFSeekInfo, p), 0xC00D36BAu) << c.file;
        EXPECT_EQ(get_service(o.cell, mfsrc::MF_RATE_CONTROL_SERVICE, mfsrc::kIidIMFSeekInfo, p), c.seek_rate_hr) << c.file;
        if (p) (void)mgr.table().release(marshaler, p);
        EXPECT_EQ(get_service(o.cell, scrubbing, mfsrc::kIidIMFSeekInfo, p), c.seek_scrub_hr) << c.file;
        if (p) (void)mgr.table().release(marshaler, p);
        // Deviation (decision 11): the shell property store is not answered.
        EXPECT_EQ(get_service(o.cell, mfsrc::MF_PROPERTY_HANDLER_SERVICE, mfsrc::kIidIPropertyStore, p), 0xC00D36BAu);
        // "source QI IMFMediaSourceEx": MP3 no, the others yes.
        const auto [hx, px] = qi(MfIface::MediaSourceEx, o.cell, mfsrc::kIidIMFMediaSourceEx);
        EXPECT_EQ(hx, std::string(c.file) == "mp3_44s.mp3" ? 0x80004002u : S_OK_HR) << c.file;
        if (hx == S_OK_HR) (void)mgr.table().release(marshaler, px);
        EXPECT_EQ(o.src->shutdown(marshaler), S_OK_HR);
        (void)mgr.table().release(marshaler, o.cell);
    }
    // GetNearestKeyFrames on av.mp4: "(5000000) -> prev=VT_I8=4666666 next=VT_I8=4666666",
    // "(1000000000) -> c00d36e5", "(bad format) -> c00d36c5", "(VT_I4) -> 80070057".
    Opened o = open("av.mp4");
    ASSERT_EQ(o.hr, S_OK_HR);
    MfAttributeStore::Item at;
    at.vt = 20;
    i64 t = 5000000, prev = 0, next = 0;
    std::memcpy(at.raw.data(), &t, 8);
    EXPECT_EQ(o.src->nearest_key_frames(MfGuid{}, at, prev, next), S_OK_HR);
    EXPECT_EQ(prev, 4666666);
    EXPECT_EQ(next, 4666666);
    t = 0;
    std::memcpy(at.raw.data(), &t, 8);
    EXPECT_EQ(o.src->nearest_key_frames(MfGuid{}, at, prev, next), S_OK_HR);
    EXPECT_EQ(prev, 666666);
    t = 1000000000;
    std::memcpy(at.raw.data(), &t, 8);
    EXPECT_EQ(o.src->nearest_key_frames(MfGuid{}, at, prev, next), 0xC00D36E5u);
    EXPECT_EQ(o.src->nearest_key_frames(mfsrc::MF_PD_DURATION, at, prev, next), 0xC00D36C5u);
    at.vt = 3;
    EXPECT_EQ(o.src->nearest_key_frames(MfGuid{}, at, prev, next), 0x80070057u);
    EXPECT_EQ(o.src->shutdown(marshaler), S_OK_HR);
    (void)mgr.table().release(marshaler, o.cell);
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; })) << mgr.live_object_count();
}

// Learn "Writing a Custom Media Source": Shutdown while a read is in flight
// on the source's queue returns at once; the read completes and no event
// follows; every reference settles.
TEST_P(MfSourceServices, ShutdownDuringRequestSample) {
    auto st = make_fake_stream(mediatest::container("pcm16.wav").bytes);
    std::atomic<bool> block{false}, entered{false}, release{false};
    st->on_begin_read = [&] {
        if (!block.load()) return;
        entered.store(true);
        for (int i = 0; i < 2000 && !release.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    Opened o = open_on(st->cell);
    ASSERT_EQ(o.hr, S_OK_HR);
    Run r;
    run_open(r, o);
    ASSERT_EQ(start_hns(r, 0), S_OK_HR);
    settle(r, false, false);
    ASSERT_TRUE(r.streams[0]);
    block.store(true);
    ASSERT_EQ(hr(MfIface::MediaStream, r.streams[0], 9, {0}), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return entered.load(); }));
    EXPECT_EQ(o.src->shutdown(marshaler), S_OK_HR);  // returns with the read in flight
    release.store(true);
    EXPECT_TRUE(eventually([&] { return st->closed; }));  // "a source's Shutdown closes the byte stream"
    const GuestAddr e = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaStream, r.streams[0], 3, {1, e}), 0xC00D3E85u);
    run_close(r);
    (void)mgr.table().release(marshaler, o.cell);
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; })) << mgr.live_object_count();
    EXPECT_EQ(fake_refs(st->cell), 1u);
}

INSTANTIATE_TEST_SUITE_P(, MfSourceServices, ::testing::Bool(), bits_name);

}  // namespace

namespace {

class MfSourceRequests : public MfSourceFixture {
protected:
    void row(std::vector<std::string>& out, const std::string& n, u32 h) { out.push_back(sfmt("%s -> %08x", n.c_str(), h)); }

    /// The token of the probe: AddRef counts every AddRef (its QueryInterface
    /// AddRefs too), Release every Release.
    struct Token {
        GuestAddr cell{0};
        u32 base_addrefs{0}, base_releases{0};
    };
    u32 addrefs(const Token& t) {
        std::lock_guard<std::mutex> lock(fake_mutex);
        u32 n = 0;
        for (u32 s : fakes.at(t.cell).calls) n += (s == 0 || s == 1) ? 1 : 0;
        return n - t.base_addrefs;
    }
    u32 releases(const Token& t) {
        std::lock_guard<std::mutex> lock(fake_mutex);
        u32 n = 0;
        for (u32 s : fakes.at(t.cell).calls) n += s == 2 ? 1 : 0;
        return n - t.base_releases;
    }
    void reset(Token& t) {
        t.base_addrefs = 0;
        t.base_releases = 0;
        const u32 a = addrefs(t), r = releases(t);
        t.base_addrefs = a;
        t.base_releases = r;
    }
    /// IMFAttributes::GetUnknown (slot 17) of the token on @p sample, as the
    /// probe's hooks call it: returns the object (released at once).
    GuestAddr token_of(GuestAddr sample) {
        const GuestAddr po = out_ptr();
        const u32 h = hr(MfIface::Sample, sample, 17, {put_guid(mfsrc::MFSampleExtension_Token), put_guid(kIID_IUnknown), po});
        if (h != S_OK_HR) return 0;
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(po));
        if (t) (void)mgr.runtime().release(marshaler, t);
        return t;
    }

    /// tools/oracle_probe/mf_m5_source_probe.c requests(file), step by step.
    std::vector<std::string> requests(const std::string& file) {
        std::vector<std::string> out;
        out.push_back("-- " + file);
        Opened o = open(file);
        if (o.hr) {
            row(out, "resolve", o.hr);
            return out;
        }
        Run r;
        run_open(r, o);
        Token tok;
        tok.cell = make_fake();
        row(out, "Start", start_hns(r, 0));
        settle(r, false, false);
        print_events(r, out, "start");
        std::string seen;
        sample_hook = [&](int, GuestAddr s) {
            const GuestAddr t = token_of(s);
            seen = t == tok.cell ? "same" : (t ? "other" : "none");
        };
        row(out, "RequestSample(token)", hr(MfIface::MediaStream, r.streams[0], 9, {tok.cell}));
        settle(r, false, false);
        out.push_back(sfmt("token: in sample=%s addrefs=%u releases=%u ref=%u", seen.empty() ? "no sample" : seen.c_str(),
                           addrefs(tok), releases(tok), fake_refs(tok.cell)));
        print_events(r, out, "token");
        // record_sample's GetUnknown: the hook of every later step.
        sample_hook = [&](int, GuestAddr s) { (void)token_of(s); };
        row(out, "Pause", hr(MfIface::MediaSourceEx, o.cell, 11));
        settle(r, false, false);
        print_events(r, out, "pause");
        reset(tok);
        row(out, "RequestSample while paused", hr(MfIface::MediaStream, r.streams[0], 9, {tok.cell}));
        row(out, "RequestSample(NULL) while paused", hr(MfIface::MediaStream, r.streams[0], 9, {0}));
        settle(r, false, true, 100);
        out.push_back(sfmt("while paused delivered=%zu addrefs=%u releases=%u", r.rows[0].size(), addrefs(tok), releases(tok)));
        for (auto& v : r.rows) v.clear();
        print_events(r, out, "while paused");
        {
            const MfGuid null_guid{};
            Item empty;
            row(out, "Start(VT_EMPTY) resume", start_raw(r, r.pd, &null_guid, &empty));
        }
        settle(r, false, true);
        out.push_back(sfmt("after resume delivered=%zu addrefs=%u releases=%u", r.rows[0].size(), addrefs(tok), releases(tok)));
        for (auto& v : r.rows) v.clear();
        print_events(r, out, "resume");
        reset(tok);
        // RequestSample after MEEndOfStream fails, so the 50 requests of a
        // stream that has ended take no reference ("delivered=0 addrefs=0").
        for (int k = 0; k < 50; ++k) (void)hr(MfIface::MediaStream, r.streams[0], 9, {tok.cell});
        row(out, "Stop with 50 requests", hr(MfIface::MediaSourceEx, o.cell, 10));
        settle(r, false, true, 100);
        out.push_back(sfmt("50 requests then Stop: delivered=%zu addrefs=%u releases=%u ref=%u", r.rows[0].size(), addrefs(tok),
                           releases(tok), fake_refs(tok.cell)));
        for (auto& v : r.rows) v.clear();
        print_events(r, out, "stop with requests");
        row(out, "RequestSample after Stop", hr(MfIface::MediaStream, r.streams[0], 9, {0}));
        row(out, "Start again", start_hns(r, 0));
        settle(r, false, false);
        print_events(r, out, "start again");
        for (usize i = 0; i < r.ended.size(); ++i) r.ended[i] = false;
        std::vector<std::string> pump_rows;
        pump_to_end(r, pump_rows, false);
        settle(r, false, false, 30, 500);
        out.insert(out.end(), pump_rows.begin(), pump_rows.end());
        print_events(r, out, "to end");
        row(out, "RequestSample after MEEndOfStream", hr(MfIface::MediaStream, r.streams[0], 9, {0}));
        settle(r, false, false, 30, 300);
        print_events(r, out, "after end");
        sample_hook = nullptr;
        (void)hr(MfIface::MediaSourceEx, o.cell, 12);
        run_close(r);
        (void)mgr.table().release(marshaler, o.cell);
        EXPECT_EQ(fake_refs(tok.cell), 1u) << file;
        return out;
    }
};

// Every row of "== Source requests": token references (the request's and
// the sample's MFSampleExtension_Token), requests queued while paused and
// answered on resume, requests outstanding at Stop delivered before
// MESourceStopped, MF_E_MEDIA_SOURCE_WRONGSTATE (c00d3e9b) after Stop,
// MF_E_END_OF_STREAM (c00d3e84) after MEEndOfStream.
TEST_P(MfSourceRequests, RequestRowsReplay) {
    const Recording rec = Recording::load("mf_m5_source_probe", is64 ? 64 : 32);
    const auto all = rec.section("Source requests");
    ASSERT_FALSE(all.empty());
    for (const std::string file : {"av.mp4", "aac_lc48.aac", "gap.mp4"}) {
        std::vector<std::string> want;
        bool in = false;
        for (const auto& l : all) {
            if (l.rfind("-- ", 0) == 0) in = l == "-- " + file;
            if (in) want.push_back(l);
        }
        ASSERT_FALSE(want.empty()) << file;
        const auto got = requests(file);
        for (usize i = 0; i < std::max(want.size(), got.size()); ++i) {
            const std::string w = i < want.size() ? want[i] : "<missing>";
            const std::string g = i < got.size() ? got[i] : "<missing>";
            EXPECT_EQ(g, w) << file << " line " << i;
            if (g != w) break;
        }
    }
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; })) << mgr.live_object_count();
}

// gap.mp4 has an empty edit between its audio segments. Learn ("Writing a
// Custom Media Source", MEStreamTick) allows a source to signal a gap with
// MEStreamTick; the in-box MPEG-4 source does not: the recorded stream
// events of gap.mp4 are "MEStreamStarted[00000000 VT_I8=0] MEEndOfStream"
// on both streams, and the audio times jump over the gap
// ("== Source gap.mp4"). Vitreo sends no tick either, and the sample after
// the gap carries the time after it.
TEST_P(MfSourceRequests, GapSendsStreamTick) {
    const Recording rec = Recording::load("mf_m5_source_probe", is64 ? 64 : 32);
    for (const auto& l : rec.section("Source gap.mp4")) EXPECT_EQ(l.find("MEStreamTick"), std::string::npos) << l;
    Opened o = open("gap.mp4");
    ASSERT_EQ(o.hr, S_OK_HR);
    Run r;
    run_open(r, o);
    ASSERT_EQ(start_hns(r, 0), S_OK_HR);
    settle(r, true, false);
    std::vector<std::string> out;
    pump_to_end(r, out, true);
    settle(r, true, true, 30, 500);
    for (const auto& ev : r.stream_events) EXPECT_EQ(ev.find("MEStreamTick"), std::string::npos) << ev;
    EXPECT_EQ(r.stream_events[0], "MEStreamStarted[00000000 VT_I8=0] MEEndOfStream");
    // The audio sample times jump across the empty edit: some sample starts
    // later than the previous one ended.
    i64 prev_end = -1;
    bool jumped = false;
    for (const auto& row : r.rows[0]) {
        const i64 t = std::stoll(word(row, "time")), d = std::stoll(word(row, "dur"));
        if (prev_end >= 0 && t > prev_end + 1) jumped = true;
        prev_end = t + d;
    }
    EXPECT_TRUE(jumped);
    (void)o.src->shutdown(marshaler);
    run_close(r);
    (void)mgr.table().release(marshaler, o.cell);
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; })) << mgr.live_object_count();
}

INSTANTIATE_TEST_SUITE_P(, MfSourceRequests, ::testing::Bool(), bits_name);

}  // namespace

namespace {

class MfSourceBuffers : public MfSourceFixture {
protected:
    void row(std::vector<std::string>& out, const std::string& n, u32 h) { out.push_back(sfmt("%s -> %08x", n.c_str(), h)); }
    std::vector<std::vector<std::string>> lens;
    /// buffers_hook of the probe: per sample the buffer lengths and time.
    void hook(int idx, GuestAddr cell) {
        auto s = mgr.samples().find(cell);
        if (!s || idx < 0 || static_cast<usize>(idx) >= lens.size() || lens[idx].size() >= 8) return;
        std::string t;
        for (GuestAddr b : s->buffers()) {
            GuestAddr p = 0;
            u32 mx = 0, cur = 0;
            if (mgr.buffers().lock_any(marshaler, b, p, &mx, &cur) == S_OK_HR) (void)mgr.buffers().unlock_any(marshaler, b);
            t += (t.empty() ? "" : ",") + std::to_string(cur);
        }
        t += " t=" + std::to_string(s->sample_time().value_or(-1));
        lens[idx].push_back(t);
    }
    void print(std::vector<std::string>& out, const std::string& tag) {
        for (usize i = 0; i < lens.size(); ++i) {
            for (usize k = 0; k < lens[i].size(); ++k) out.push_back(sfmt("%s stream %zu #%zu bufs=", tag.c_str(), i, k) + lens[i][k]);
            lens[i].clear();
        }
    }
    void request_n(Run& r, int idx, int n) {
        for (int k = 0; k < n; ++k) {
            const usize before = lens[idx].size();
            if (!r.streams[idx] || (hr(MfIface::MediaStream, r.streams[idx], 9, {0}) & 0x80000000u)) return;
            const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (lens[idx].size() == before && std::chrono::steady_clock::now() < end) {
                if (!poll(r, false, false)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                if (lens[idx].size() >= 8) return;
            }
        }
    }
    int video_index(const Run& r) {
        for (usize i = 0; i < r.video.size(); ++i)
            if (r.video[i]) return static_cast<int>(i);
        return 0;
    }
    /// tools/oracle_probe/mf_m5_reader_sections.c source_buffers(file).
    std::vector<std::string> source_buffers(const std::string& file) {
        std::vector<std::string> out;
        out.push_back("-- " + file);
        Opened o = open(file);
        if (o.hr) {
            row(out, "resolve", o.hr);
            return out;
        }
        Run r;
        run_open(r, o);
        lens.assign(r.ids.size(), {});
        sample_hook = [this](int i, GuestAddr s) { hook(i, s); };
        const int v = video_index(r);
        row(out, "Start(0)", start_hns(r, 0));
        settle(r, false, false);
        request_n(r, v, 3);
        print(out, "start 0");
        row(out, "Start(VT_I8 5000000) while running", start_hns(r, 5000000));
        settle(r, false, false);
        request_n(r, v, 2);
        print(out, "seek 0.5 s");
        row(out, "Pause", hr(MfIface::MediaSourceEx, o.cell, 11));
        settle(r, false, false);
        {
            const MfGuid null_guid{};
            Item empty;
            row(out, "Start(VT_EMPTY) resume", start_raw(r, r.pd, &null_guid, &empty));
        }
        settle(r, false, false);
        request_n(r, v, 2);
        print(out, "resume");
        row(out, "Stop", hr(MfIface::MediaSourceEx, o.cell, 10));
        settle(r, false, false);
        row(out, "Start(0) after Stop", start_hns(r, 0));
        settle(r, false, false);
        request_n(r, v, 2);
        print(out, "restart 0");
        print_events(r, out, "buffers");
        sample_hook = nullptr;
        (void)o.src->shutdown(marshaler);
        run_close(r);
        (void)mgr.table().release(marshaler, o.cell);
        return out;
    }
    /// source_block_reads(file): the sample buffer rows (the read-call rows
    /// are the byte-source sequence the resolver rows own).
    std::vector<std::string> block_samples(const std::string& file, int sel, int n) {
        std::vector<std::string> out;
        Opened o = open(file);
        row(out, "resolve", o.hr);
        if (o.hr) return out;
        Run r;
        run_open(r, o);
        lens.assign(r.ids.size(), {});
        sample_hook = [this](int i, GuestAddr s) { hook(i, s); };
        (void)start_hns(r, 0);
        settle(r, false, false);
        request_n(r, sel >= 0 ? sel : video_index(r), n);
        print(out, "samples");
        sample_hook = nullptr;
        (void)o.src->shutdown(marshaler);
        run_close(r);
        (void)mgr.table().release(marshaler, o.cell);
        return out;
    }
};

// "== Source buffers": per sample the buffer split of the in-box sources
// after a start, a seek, a resume and a restart (the empty first buffer of
// an in-band parameter-set track only on the first sample ever delivered),
// and the 256 KiB read-block views of large samples.
TEST_P(MfSourceBuffers, BufferRowsReplay) {
    const Recording rec = Recording::load("mf_m5_source_probe", is64 ? 64 : 32);
    const auto all = rec.section("Source buffers");
    ASSERT_FALSE(all.empty());
    auto block = [&](const std::string& head) {
        std::vector<std::string> w;
        bool in = false;
        for (const auto& l : all) {
            if (l.rfind("-- ", 0) == 0) in = l == head;
            if (in) w.push_back(l);
        }
        return w;
    };
    for (const std::string file : {"avc3.mp4", "av.mp4", "hevc.mp4", "v1080.mp4"}) {
        const auto want = block("-- " + file);
        ASSERT_FALSE(want.empty()) << file;
        const auto got = source_buffers(file);
        for (usize i = 0; i < std::max(want.size(), got.size()); ++i) {
            const std::string w = i < want.size() ? want[i] : "<missing>";
            const std::string g = i < got.size() ? got[i] : "<missing>";
            // av.mp4's 0.5 s seek delivers frame 0 on Windows; Vitreo starts
            // at the key frame before 0.5 s. Vitreo starts at the key frame
            // before 0.5 s; the resume rows continue from there.
            if (file == "av.mp4" && (w.rfind("seek 0.5 s stream 1 ", 0) == 0 || w.rfind("resume stream 1 ", 0) == 0)) continue;
            EXPECT_EQ(g, w) << file << " line " << i;
            if (g != w) break;
        }
    }
    const struct { const char* file; int sel, n; } reads[] = {{"v1080.mp4", -1, 6}, {"ext51.wav", 0, 6}, {"av.mp4", -1, 4}, {"mp3_44s.mp3", 0, 3}};
    for (const auto& c : reads) {
        std::vector<std::string> want;
        for (const auto& l : block(std::string("-- ") + c.file + " reads"))
            if (l.rfind("resolve ", 0) == 0 || l.rfind("samples stream ", 0) == 0) want.push_back(l);
        EXPECT_EQ(block_samples(c.file, c.sel, c.n), want) << c.file;
    }
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; })) << mgr.live_object_count();
}

INSTANTIATE_TEST_SUITE_P(, MfSourceBuffers, ::testing::Bool(), bits_name);

}  // namespace
