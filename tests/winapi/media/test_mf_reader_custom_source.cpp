// SPDX-License-Identifier: LGPL-2.1-only
// The Source Reader over a guest-implemented IMFMediaSource, replayed against
// tests/oracle_data/mf_reader_probe{64,32}.expected "== Reader custom source"
// (the R3 call sequence; both ABIs). The guest source is a FakeGuestObject that
// logs its calls and forwards them to a Vitreo source, so the samples and
// events are real; the streams are the Vitreo source's.
#include "mf_reader_harness.hpp"
#include "winapi/media/mfreadwrite/mfreadwrite_exports.hpp"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

class MfReaderCustomSource : public MfReaderFixture {
protected:
    struct Guest {
        GuestAddr obj{0};
        Opened inner;
        GuestAddr created_pd{0};
        std::mutex mu;
        std::vector<std::string> calls;
        u32 shutdowns{0};
    };
    std::string iid_name(const MfGuid& g) {
        const std::pair<MfGuid, const char*> n[] = {
            {mfsrc::kIidIMFMediaSourceEx, "IID_IMFMediaSourceEx"}, {mfsrc::kIidIMFAttributes, "IID_IMFAttributes"},
            {mfsrc::kIidIMFMediaSource2, "{fbb03414-d13b-4786-8319-5ac51fc0a136}"},
            {mfsrc::kIidIMFRealTimeClient, "IID_IMFRealTimeClient"}, {mfsrc::kIidIMFRealTimeClientEx, "IID_IMFRealTimeClientEx"},
            {mfsrc::kIidIMFMediaSource, "IID_IMFMediaSource"}, {mfsrc::kIidIMFMediaEventGenerator, "IID_IMFMediaEventGenerator"},
            {mfsrc::kIidIMFGetService, "IID_IMFGetService"}};
        for (const auto& [k, v] : n)
            if (k == g) return v;
        return source_guid_name(g, false);
    }
    std::shared_ptr<Guest> make_guest(const std::string& file) {
        auto g = std::make_shared<Guest>();
        g->inner = open(file);
        EXPECT_EQ(g->inner.hr, 0u);
        g->obj = make_fake({mfsrc::kIidIMFMediaSource, mfsrc::kIidIMFMediaEventGenerator});
        FakeGuestObject& f = fake(g->obj);
        const GuestAddr inner = g->inner.cell;
        auto log = [g](const std::string& s) {
            std::lock_guard<std::mutex> lock(g->mu);
            g->calls.push_back(s);
        };
        f.slots[0] = [this, g, log](Marshaler& m, const u64* a, usize) -> u32 {
            MfGuid iid{};
            (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), iid);
            if (!(iid == kIID_IUnknown)) log("QI(" + iid_name(iid) + ")");
            const bool ok = iid == kIID_IUnknown || iid == mfsrc::kIidIMFMediaSource || iid == mfsrc::kIidIMFMediaEventGenerator;
            (void)m.write_ptr(static_cast<GuestAddr>(a[2]), ok ? g->obj : 0);
            if (ok) {
                std::lock_guard<std::mutex> lock(fake_mutex);
                ++fakes.at(g->obj).refs;
            }
            return ok ? S_OK_HR : E_NOINTERFACE_HR;
        };
        const char* names[] = {"", "", "", "GetEvent", "BeginGetEvent", "EndGetEvent", "QueueEvent", "GetCharacteristics",
                               "CreatePresentationDescriptor", "Start", "Stop", "Pause", "Shutdown"};
        for (u32 slot = 3; slot <= 12; ++slot) {
            f.slots[slot] = [this, g, log, inner, slot, name = std::string(names[slot])](Marshaler& m, const u64* a, usize n) -> u32 {
                std::vector<u64> v(a, a + n);
                v[0] = inner;
                if (slot == 9) {
                    const GuestAddr pv = static_cast<GuestAddr>(a[3]);
                    const u16 vt = m.read_u16(pv).value_or(0);
                    MfGuid fmt{};
                    if (a[2]) (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[2]), fmt);
                    log(sfmt("Start(%s,%s,pd=%s)", fmt == MfGuid{} ? "GUID_NULL" : "other", vt == 20 ? "VT_I8" : vt == 0 ? "VT_EMPTY" : "vt?",
                             a[1] == g->created_pd ? "same" : "other"));
                } else if (slot != 5 && slot != 3) {
                    log(name);
                }
                if (slot == 12) ++g->shutdowns;
                const u32 h = mgr.runtime().call(m, inner, slot, v.data(), v.size());
                if (slot == 8 && h == 0 && !g->created_pd) g->created_pd = static_cast<GuestAddr>(m.read_ptr(static_cast<GuestAddr>(a[1])).value_or(0));
                return h;
            };
        }
        return g;
    }
    std::vector<std::string> calls_of(Guest& g) {
        std::lock_guard<std::mutex> lock(g.mu);
        auto c = g.calls;
        g.calls.clear();
        return c;
    }
    GuestAddr create(Guest& g, GuestAddr attributes, u32& h) {
        GuestAddr r = 0;
        h = mf_source_reader_from_media_source(mgr, marshaler, g.obj, attributes, r);
        if (r) readers.push_back(r);
        return r;
    }
};

// "R3 normal" and "R3 DISCONNECT_MEDIASOURCE_ON_SHUTDOWN".
TEST_P(MfReaderCustomSource, CallSequenceReplay) {
    const auto want = rec("mf_reader_probe").section("Reader custom source");
    for (const bool disconnect : {false, true}) {
        const std::string tag = disconnect ? "R3 DISCONNECT_MEDIASOURCE_ON_SHUTDOWN" : "R3 normal";
        std::vector<std::string> create_rows, read_rows, release_rows;
        for (const auto& l : want) {
            if (l.rfind(tag + " call during create: ", 0) == 0) create_rows.push_back(l.substr(tag.size() + 21));
            if (l.rfind(tag + " call while reading: ", 0) == 0 && l.find(": stream ") == std::string::npos)
                read_rows.push_back(l.substr(tag.size() + 21));
            if (l.rfind(tag + " call on release: ", 0) == 0) release_rows.push_back(l.substr(tag.size() + 18));
        }
        // Deviation: the undocumented QI({7f02a37e-...}) is not made.
        create_rows.erase(std::remove(create_rows.begin(), create_rows.end(), "QI({7f02a37e-4e81-11e0-8f3e-d057dfd72085})"),
                          create_rows.end());
        auto g = make_guest("v.mp4");
        u32 h = 0;
        const GuestAddr a = disconnect ? attrs({u32_item(mfsrc::MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN, 1)}) : 0;
        const GuestAddr r = create(*g, a, h);
        EXPECT_EQ(sfmt("%s MFCreateSourceReaderFromMediaSource -> %08x", tag.c_str(), h),
                  sfmt("%s MFCreateSourceReaderFromMediaSource -> 00000000", tag.c_str()));
        ASSERT_NE(r, 0u);
        EXPECT_EQ(calls_of(*g), create_rows) << tag;
        EXPECT_EQ(set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12), 0u);
        int frames = 0;
        u32 end_flags = 0;
        for (int i = 0; i < 100; ++i) {
            Read x = read(r, 0);
            ASSERT_EQ(x.hr, 0u);
            if (x.sample) ++frames;
            drop(x);
            if (x.flags & 2) {
                end_flags = x.flags;
                break;
            }
        }
        EXPECT_EQ(sfmt("EOS: flags=%s", flag_text(end_flags).c_str()), "EOS: flags=MF_SOURCE_READERF_ENDOFSTREAM");
        EXPECT_EQ(frames, 24);  // "R3 normal: frames=24"
        auto during = calls_of(*g);
        std::vector<std::string> distinct;
        for (const auto& c : during)
            if (c != "BeginGetEvent" && std::find(distinct.begin(), distinct.end(), c) == distinct.end()) distinct.push_back(c);
        EXPECT_EQ(distinct, read_rows) << tag;
        release_reader(r);
        auto rel = calls_of(*g);
        rel.erase(std::remove(rel.begin(), rel.end(), "BeginGetEvent"), rel.end());
        EXPECT_EQ(rel, release_rows) << tag;
        EXPECT_EQ(g->shutdowns, disconnect ? 0u : 1u);  // "source Shutdown calls on reader release: 1 / 0"
        if (disconnect) (void)g->inner.src->shutdown(marshaler);
        (void)mgr.table().release(marshaler, g->inner.cell);
        if (a) (void)mgr.table().release(marshaler, a);
    }
}

// The same v.mp4 rows through a guest source and a Vitreo one.
TEST_P(MfReaderCustomSource, SameRowsOverHostAndGuestSources) {
    auto run = [&](GuestAddr r) {
        std::vector<std::string> rows;
        EXPECT_EQ(set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12), 0u);
        for (int i = 0; i < 100; ++i) {
            Read x = read(r, 0);
            rows.push_back(sfmt("%08x %s %lld %d", x.hr, flag_text(x.flags).c_str(), static_cast<long long>(x.ts),
                                x.sample ? barcode(r, 0, x.sample) : -1));
            drop(x);
            if (x.hr || (x.flags & 2)) break;
        }
        return rows;
    };
    const GuestAddr host = open_reader("v.mp4");
    ASSERT_NE(host, 0u);
    const auto a = run(host);
    release_reader(host);
    auto g = make_guest("v.mp4");
    u32 h = 0;
    const GuestAddr guest = create(*g, 0, h);
    ASSERT_EQ(h, 0u);
    const auto b = run(guest);
    release_reader(guest);
    (void)mgr.table().release(marshaler, g->inner.cell);
    EXPECT_EQ(a, b);
    EXPECT_EQ(a.size(), 25u);
}

INSTANTIATE_TEST_SUITE_P(, MfReaderCustomSource, ::testing::Bool(), bits_name);

}  // namespace
