// SPDX-License-Identifier: LGPL-2.1-only
// The Source Reader over a guest-implemented IMFMediaSource AND IMFMediaStream,
// replayed against tests/oracle_data/mf_reader_probe{64,32} .expected "==
// Reader custom source" -- every row, the stream-level calls included (both
// ABIs).
//
// The guest source is a port of tools/oracle_probe/mf_reader_probe.c's
// custom source (make_source / custom_run): FakeGuestObjects for the source
// and its one stream over Vitreo event queues and descriptors, emitting the
// Learn "Writing a Custom Media Source" event sequence (MENewStream or, in
// mode 2, MEUpdatedStream; MESourceStarted; MEStreamStarted unless mode 1;
// MEMediaSample per RequestSample with the token set; MEEndOfStream and
// MEEndOfPresentation after the last access unit of h264_a). Calls are logged
// as the probe logs them: distinct, in first-occurrence order.
//
// Deviation: the undocumented QI({7f02a37e-...}) the Windows reader makes
// during creation is not made by Vitreo.
#include "mf_reader_harness.hpp"
#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_descriptors.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfreadwrite/mfreadwrite_exports.hpp"

#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

// MediaEventType (mfobjects.h).
enum : u32 {
    kMESourceStarted = 201, kMEStreamStarted = 202, kMENewStream = 205, kMEUpdatedStream = 206,
    kMESourceStopped = 207, kMEStreamStopped = 208, kMEEndOfPresentation = 211, kMEEndOfStream = 212,
    kMEMediaSample = 213,
};
// The probe's unknown compressed subtype.
constexpr MfGuid kUnknownSubtype = mf_guid(0x7a1c0501, 0x6666, 0x4f4f, 0xa0, 0xa0, 1, 2, 3, 4, 5, 6);

class MfReaderGuestSource : public MfReaderFixture {
protected:
    struct Src {
        GuestAddr obj{0}, stm{0};   // the fakes
        GuestAddr q{0}, sq{0};      // Vitreo event queues (one reference each)
        GuestAddr pd{0}, sd{0};     // the source's own descriptors (one reference each)
        int mode{0};
        bool started{false};
        int next{0};
        std::atomic<int> requests{0}, tokens{0}, shutdowns{0};
        std::mutex mu;
        std::vector<std::string> log;  // distinct, first-occurrence order
        usize printed{0};
    };

    std::string iid_name(const MfGuid& g) {
        const std::pair<MfGuid, const char*> n[] = {
            {mfsrc::kIidIMFMediaSourceEx, "IID_IMFMediaSourceEx"}, {mfsrc::kIidIMFAttributes, "IID_IMFAttributes"},
            {mfsrc::kIidIMFMediaSource2, "{fbb03414-d13b-4786-8319-5ac51fc0a136}"},
            {mfsrc::kIidIMFRealTimeClient, "IID_IMFRealTimeClient"}, {mfsrc::kIidIMFRealTimeClientEx, "IID_IMFRealTimeClientEx"},
            {mfsrc::kIidIMFGetService, "IID_IMFGetService"}};
        for (const auto& [k, v] : n)
            if (k == g) return v;
        return source_guid_name(g, false);
    }
    static void src_log(Src& s, const std::string& what) {
        std::lock_guard<std::mutex> lock(s.mu);
        if (std::find(s.log.begin(), s.log.end(), what) == s.log.end()) s.log.push_back(what);
    }
    /// print_log: the entries added since the last call, one row each.
    static void print_log(std::vector<std::string>& out, const std::string& tag, Src& s, const char* when) {
        std::lock_guard<std::mutex> lock(s.mu);
        if (s.printed == s.log.size()) out.push_back(tag + " " + when + ": (none)");
        for (; s.printed < s.log.size(); ++s.printed) out.push_back(tag + " " + when + ": " + s.log[s.printed]);
    }
    MfAttributeStore::Item unknown(GuestAddr p) {
        MfAttributeStore::Item it;
        it.vt = kVtUnknown;
        it.punk = p;
        return it;
    }
    static MfAttributeStore::Item i8_zero() {
        MfAttributeStore::Item it;
        it.vt = kVtI8;  // the union bytes: 0
        return it;
    }
    u32 queue(Marshaler& m, GuestAddr q, u32 type, const MfAttributeStore::Item& v) {
        return mgr.events().queue_event_param(m, q, type, MfGuid{}, 0, v);
    }
    /// au_sample of mf_probe_common.h for AU @p i of h264_a, on any thread.
    GuestAddr au_sample_on(Marshaler& m, usize i) {
        const auto& es = mediatest::cached("h264_a");
        const auto& a = es.aus[i];
        MfRuntime& rt = mgr.runtime();
        const GuestAddr o = rt.task_alloc(16);
        GuestAddr smp = 0, buf = 0;
        if (o && mgr.buffers().create_memory(m, static_cast<u32>(a.size), o) == 0) buf = static_cast<GuestAddr>(m.read_ptr(o).value_or(0));
        if (o && mgr.samples().create(m, o + 8) == 0) smp = static_cast<GuestAddr>(m.read_ptr(o + 8).value_or(0));
        if (o) rt.task_free(o);
        if (!smp || !buf) return 0;
        auto b = mgr.buffers().find(buf);
        GuestAddr data = 0;
        if (b->lock(m, data) == 0) {
            (void)m.memory().write_bytes(data, es.bytes.data() + a.offset, a.size);
            (void)b->unlock(m);
            (void)b->set_current_length(static_cast<u32>(a.size));
        }
        auto s = mgr.samples().find(smp);
        s->add_buffer(m, buf);
        (void)mgr.table().release(m, buf);
        s->set_sample_time(a.pts);
        s->set_sample_duration(333333);
        s->attrs.set_u32(m, mft::MFSampleExtension_CleanPoint, a.key ? 1 : 0);
        s->attrs.set_u64(m, mft::MFSampleExtension_DecodeTimestamp, static_cast<u64>(a.dts));
        return smp;
    }

    /// make_source(mode, subtype).
    std::shared_ptr<Src> make_source(int mode, const MfGuid& subtype) {
        auto s = std::make_shared<Src>();
        s->mode = mode;
        const auto& es = mediatest::cached("h264_a");
        EXPECT_EQ(mgr.events().create_queue(marshaler, out_ptr_at(0)), S_OK_HR);
        s->q = static_cast<GuestAddr>(rd_ptr(last_out));
        EXPECT_EQ(mgr.events().create_queue(marshaler, out_ptr_at(1)), S_OK_HR);
        s->sq = static_cast<GuestAddr>(rd_ptr(last_out));
        // MF_MT_MPEG_SEQUENCE_HEADER: the first AU's bytes up to its first slice / SEI NAL.
        std::vector<u8> hdr;
        if (!es.aus.empty()) {
            const u8* p0 = es.bytes.data() + es.aus[0].offset;
            usize i = 0;
            for (; i + 4 < es.aus[0].size && i < 256; ++i) {
                const u8* p = p0 + i;
                if (p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1 &&
                    ((p[4] & 0x1f) == 5 || (p[4] & 0x1f) == 1 || (p[4] & 0x1f) == 6))
                    break;
            }
            hdr.assign(p0, p0 + i);
        }
        const GuestAddr t = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::MediaType, t), S_OK_HR);
        const GuestAddr type = static_cast<GuestAddr>(rd_ptr(t));
        auto to = mgr.table().find_as<MfMediaTypeObject>(type);
        to->attrs.set_guid(marshaler, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        to->attrs.set_guid(marshaler, mfguid::MF_MT_SUBTYPE, subtype);
        to->attrs.set_u64(marshaler, mfguid::MF_MT_FRAME_SIZE, (u64{176} << 32) | 144);
        to->attrs.set_u64(marshaler, mfguid::MF_MT_FRAME_RATE, (u64{30} << 32) | 1);
        if (!hdr.empty()) to->attrs.set_blob(marshaler, mfguid::MF_MT_MPEG_SEQUENCE_HEADER, hdr);
        const GuestAddr arr = alloc(8);
        EXPECT_TRUE(marshaler.write_ptr(arr, type).is_ok());
        const GuestAddr so = out_ptr();
        EXPECT_EQ(mgr.descriptors().create_stream_descriptor(marshaler, 1, 1, arr, so), S_OK_HR);
        s->sd = static_cast<GuestAddr>(rd_ptr(so));
        const GuestAddr ho = out_ptr();
        EXPECT_EQ(hr(MfIface::StreamDescriptor, s->sd, 34, {ho}), S_OK_HR);  // GetMediaTypeHandler
        const GuestAddr h = static_cast<GuestAddr>(rd_ptr(ho));
        EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, 6, {type}), S_OK_HR);    // SetCurrentMediaType
        (void)release(MfIface::MediaTypeHandler, h);
        (void)release(MfIface::MediaType, type);
        const GuestAddr sds = alloc(8);
        EXPECT_TRUE(marshaler.write_ptr(sds, s->sd).is_ok());
        const GuestAddr po = out_ptr();
        EXPECT_EQ(mgr.descriptors().create_presentation_descriptor(marshaler, 1, sds, po), S_OK_HR);
        s->pd = static_cast<GuestAddr>(rd_ptr(po));
        EXPECT_EQ(hr(MfIface::PresentationDescriptor, s->pd, 35, {0}), S_OK_HR);  // SelectStream(0)
        mgr.table().find_as<MfAttributeObject>(s->pd)->attrs.set_u64(marshaler, mfsrc::MF_PD_DURATION, 24 * 333333ULL);

        s->obj = make_fake({mfsrc::kIidIMFMediaSource, mfsrc::kIidIMFMediaEventGenerator});
        s->stm = make_fake({mfsrc::kIidIMFMediaStream, mfsrc::kIidIMFMediaEventGenerator});
        MfRuntime& rt = mgr.runtime();
        std::weak_ptr<Src> w = s;
        const auto qi = [this, w](bool stream) {
            return [this, w, stream](Marshaler& m, const u64* a, usize) -> u32 {
                auto s = w.lock();
                MfGuid iid{};
                (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), iid);
                const GuestAddr self = stream ? s->stm : s->obj;
                const bool ok = iid == kIID_IUnknown || iid == mfsrc::kIidIMFMediaEventGenerator ||
                                iid == (stream ? mfsrc::kIidIMFMediaStream : mfsrc::kIidIMFMediaSource);
                if (!ok) src_log(*s, (stream ? "stream QI(" : "QI(") + iid_name(iid) + ")");
                (void)m.write_ptr(static_cast<GuestAddr>(a[2]), ok ? self : 0);
                if (ok) {
                    std::lock_guard<std::mutex> lock(fake_mutex);
                    ++fakes.at(self).refs;
                }
                return ok ? S_OK_HR : E_NOINTERFACE_HR;
            };
        };
        // Forwards to an event queue slot (GetEvent 3, BeginGetEvent 4, EndGetEvent 5, QueueEventParamVar 7).
        const auto fwd = [&rt, w](bool stream, u32 qslot, const char* name) {
            return [&rt, w, stream, qslot, name = std::string(name)](Marshaler& m, const u64* a, usize n) -> u32 {
                auto s = w.lock();
                if (!name.empty()) src_log(*s, name);
                std::vector<u64> v(a, a + n);
                v[0] = stream ? s->sq : s->q;
                return rt.call(m, v[0], qslot, v.data(), v.size());
            };
        };
        FakeGuestObject& f = fake(s->obj);
        f.slots[0] = qi(false);
        f.slots[3] = fwd(false, 3, "GetEvent");
        f.slots[4] = fwd(false, 4, "BeginGetEvent");
        f.slots[5] = fwd(false, 5, "");
        f.slots[6] = fwd(false, 7, "");
        f.slots[7] = [w](Marshaler& m, const u64* a, usize) -> u32 {
            src_log(*w.lock(), "GetCharacteristics");
            (void)m.write_u32(static_cast<GuestAddr>(a[1]), 0x4 | 0x2);  // MFMEDIASOURCE_CAN_PAUSE | CAN_SEEK
            return S_OK_HR;
        };
        f.slots[8] = [&rt, w](Marshaler& m, const u64* a, usize) -> u32 {
            auto s = w.lock();
            src_log(*s, "CreatePresentationDescriptor");
            const u64 c[2] = {s->pd, a[1]};
            return rt.call(m, s->pd, 37, c, 2);  // Clone
        };
        f.slots[9] = [this, w](Marshaler& m, const u64* a, usize) -> u32 {
            auto s = w.lock();
            MfGuid fmt{};
            if (a[2]) (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[2]), fmt);
            const GuestAddr pv = static_cast<GuestAddr>(a[3]);
            const u16 vt = pv ? m.read_u16(pv).value_or(0) : 0;
            src_log(*s, sfmt("Start(%s,%s,pd=%s)", fmt == MfGuid{} ? "GUID_NULL" : "other",
                             !pv ? "null" : vt == kVtI8 ? "VT_I8" : vt == kVtEmpty ? "VT_EMPTY" : "vt?",
                             static_cast<GuestAddr>(a[1]) == s->pd ? "same" : "other"));
            (void)queue(m, s->q, s->mode == 2 || s->started ? kMEUpdatedStream : kMENewStream, unknown(s->stm));
            (void)queue(m, s->q, kMESourceStarted, i8_zero());
            if (s->mode != 1) (void)queue(m, s->sq, kMEStreamStarted, i8_zero());
            s->started = true;
            return S_OK_HR;
        };
        f.slots[10] = [this, w](Marshaler& m, const u64*, usize) -> u32 {
            auto s = w.lock();
            src_log(*s, "Stop");
            (void)queue(m, s->sq, kMEStreamStopped, MfAttributeStore::Item{});
            (void)queue(m, s->q, kMESourceStopped, MfAttributeStore::Item{});
            return S_OK_HR;
        };
        f.slots[11] = [w](Marshaler&, const u64*, usize) -> u32 {
            src_log(*w.lock(), "Pause");
            return mfsrc::kMfEInvalidStateTransition;
        };
        f.slots[12] = [&rt, w](Marshaler& m, const u64*, usize) -> u32 {
            auto s = w.lock();
            src_log(*s, "Shutdown");
            ++s->shutdowns;
            for (GuestAddr q : {s->q, s->sq}) {
                const u64 x[1] = {q};
                (void)rt.call(m, q, 9, x, 1);
            }
            return S_OK_HR;
        };
        FakeGuestObject& g = fake(s->stm);
        g.slots[0] = qi(true);
        g.slots[3] = fwd(true, 3, "");
        g.slots[4] = fwd(true, 4, "stream BeginGetEvent");
        g.slots[5] = fwd(true, 5, "");
        g.slots[6] = fwd(true, 7, "");
        g.slots[7] = [this, w](Marshaler& m, const u64* a, usize) -> u32 {
            auto s = w.lock();
            src_log(*s, "stream GetMediaSource");
            (void)m.write_ptr(static_cast<GuestAddr>(a[1]), s->obj);
            std::lock_guard<std::mutex> lock(fake_mutex);
            ++fakes.at(s->obj).refs;
            return S_OK_HR;
        };
        g.slots[8] = [&rt, w](Marshaler& m, const u64* a, usize) -> u32 {
            auto s = w.lock();
            src_log(*s, "stream GetStreamDescriptor");
            rt.add_ref(m, s->sd);
            (void)m.write_ptr(static_cast<GuestAddr>(a[1]), s->sd);
            return S_OK_HR;
        };
        g.slots[9] = [this, w, count = es.aus.size()](Marshaler& m, const u64* a, usize) -> u32 {
            auto s = w.lock();
            src_log(*s, "stream RequestSample");
            ++s->requests;
            const GuestAddr token = static_cast<GuestAddr>(a[1]);
            if (token) ++s->tokens;
            if (static_cast<usize>(s->next) >= count) {
                (void)queue(m, s->sq, kMEEndOfStream, MfAttributeStore::Item{});
                (void)queue(m, s->q, kMEEndOfPresentation, MfAttributeStore::Item{});
                return S_OK_HR;
            }
            const GuestAddr smp = au_sample_on(m, static_cast<usize>(s->next++));
            if (token) {
                MfAttributeStore::Item it = unknown(token);
                it.key = mfsrc::MFSampleExtension_Token;
                mgr.samples().find(smp)->attrs.set(m, it);
            }
            (void)queue(m, s->sq, kMEMediaSample, unknown(smp));
            (void)mgr.table().release(m, smp);
            return S_OK_HR;
        };
        return s;
    }
    void destroy(Src& s) {
        for (GuestAddr q : {s.q, s.sq}) {
            (void)hr(MfIface::MediaEventQueue, q, 9, {});  // Shutdown (idempotent)
            (void)release(MfIface::MediaEventQueue, q);
        }
        (void)release(MfIface::PresentationDescriptor, s.pd);
        (void)release(MfIface::StreamDescriptor, s.sd);
    }
    GuestAddr out_ptr_at(int) {
        last_out = out_ptr();
        return last_out;
    }

    /// custom_run(tag, mode, disconnect).
    void custom_run(std::vector<std::string>& out, const std::string& tag, int mode, bool disconnect) {
        auto s = make_source(mode, mft::MFVideoFormat_H264);
        const GuestAddr a = attrs(disconnect ? std::vector<MfAttributeStore::Item>{u32_item(
                                                   mfsrc::MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN, 1)}
                                             : std::vector<MfAttributeStore::Item>{});
        GuestAddr r = 0;
        const u32 h = mf_source_reader_from_media_source(mgr, marshaler, s->obj, a, r);
        out.push_back(sfmt("%s MFCreateSourceReaderFromMediaSource -> %08x", tag.c_str(), h));
        print_log(out, tag, *s, "call during create");
        if (r) {
            out.push_back(sfmt("%s SetCurrentMediaType(NV12) -> %08x", tag.c_str(),
                               set_type(r, 0, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12)));
            if (mode == 0 || mode == 2) {
                int frames = 0;
                for (int i = 0; i < 60; ++i) {
                    Read x = read(r, 0);
                    if (x.hr & 0x80000000u) {
                        out.push_back(sfmt("%s ReadSample %d -> %08x", tag.c_str(), i, x.hr));
                        break;
                    }
                    if (x.sample) ++frames;
                    drop(x);
                    if (x.flags & 0x2) {
                        out.push_back(tag + " EOS: flags=" + flag_text(x.flags));
                        break;
                    }
                }
                out.push_back(sfmt("%s: frames=%d requests=%d requests_with_token=%d", tag.c_str(), frames,
                                   s->requests.load(), s->tokens.load()));
            } else {
                // The read waits for MEStreamStarted; queue it late (the probe waits 3 s).
                std::atomic<bool> done{false};
                std::atomic<u32> rhr{0};
                const GuestAddr pidx = alloc(4), pfl = alloc(4), pts = alloc(8), ps = out_ptr();
                std::thread t([&, x64 = is64] {
                    const u64 args[7] = {r, 0, 0, pidx, pfl, pts, ps};
                    rhr = call_own_cell(r, rs::ReadSample, args, 7, x64);
                    done = true;
                });
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                if (!done.load()) {
                    out.push_back(tag + " first ReadSample: pending at 3 s");
                    (void)queue(marshaler, s->sq, kMEStreamStarted, i8_zero());
                    EXPECT_TRUE(eventually([&] { return done.load(); }, 5000));
                    t.join();
                    const GuestAddr smp = static_cast<GuestAddr>(rd_ptr(ps));
                    out.push_back(sfmt("%s first ReadSample after late MEStreamStarted -> %08x sample=%s flags=%s", tag.c_str(),
                                       rhr.load(), smp ? "set" : "null", flag_text(rd32(pfl)).c_str()));
                    if (smp) (void)mgr.runtime().release(marshaler, smp);
                } else {
                    t.join();
                    out.push_back(sfmt("%s first ReadSample -> %08x", tag.c_str(), rhr.load()));
                }
            }
            print_log(out, tag, *s, "call while reading");
            const int before = s->shutdowns.load();
            auto it = std::find(readers.begin(), readers.end(), r);
            if (it != readers.end()) readers.erase(it);
            (void)release(MfIface::SourceReaderEx, r);
            out.push_back(sfmt("%s source Shutdown calls on reader release: %d", tag.c_str(), s->shutdowns.load() - before));
            print_log(out, tag, *s, "call on release");
        }
        if (a) (void)mgr.table().release(marshaler, a);
        destroy(*s);
    }

    GuestAddr last_out{0};
};

TEST_P(MfReaderGuestSource, EveryCustomSourceRowReplays) {
    std::vector<std::string> got;
    custom_run(got, "R3 normal", 0, false);
    custom_run(got, "R3 DISCONNECT_MEDIASOURCE_ON_SHUTDOWN", 0, true);
    custom_run(got, "R3 MEUpdatedStream instead of MENewStream", 2, false);
    custom_run(got, "R3 no MEStreamStarted", 1, false);
    {
        auto s = make_source(0, kUnknownSubtype);
        GuestAddr r = 0;
        const u32 h = mf_source_reader_from_media_source(mgr, marshaler, s->obj, 0, r);
        got.push_back(sfmt("R3 unknown compressed subtype: create -> %08x", h));
        if (r) {
            got.push_back(sfmt("R3 unknown compressed subtype: SetCurrentMediaType(NV12) -> %08x",
                               set_type(r, 0, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12)));
            (void)release(MfIface::SourceReaderEx, r);
        }
        destroy(*s);
    }
    std::vector<std::string> want;
    for (const auto& l : rec("mf_reader_probe").section("Reader custom source")) {
        // Deviation: the undocumented QI({7f02a37e-...}) is not made.
        if (l.find("call during create: QI({7f02a37e-4e81-11e0-8f3e-d057dfd72085})") != std::string::npos) continue;
        want.push_back(l);
    }
    ASSERT_EQ(want.size(), 74u);  // the recorded section less the 4 QI({7f02a37e-...}) rows
    expect_section(got, want, "Reader custom source");
}

INSTANTIATE_TEST_SUITE_P(, MfReaderGuestSource, ::testing::Bool(), bits_name);

}  // namespace
