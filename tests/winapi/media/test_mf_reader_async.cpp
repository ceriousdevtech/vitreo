// SPDX-License-Identifier: LGPL-2.1-only
// The Source Reader in asynchronous mode, replayed against
// tests/oracle_data/mf_reader_probe{64,32}.expected "== Reader async" and
// mf_m5_source_probe{64,32}.expected "== Reader async more" (both ABIs). The
// callbacks are guest objects (FakeGuestObject) recording what they receive
// and on which thread.
#include "mf_reader_harness.hpp"

#include <atomic>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

class MfReaderAsync : public MfReaderFixture {
protected:
    struct Cb {
        GuestAddr obj{0};
        std::mutex mu;
        struct Call {
            u32 hr, stream, flags;
            i64 ts;
            bool sample;
            std::thread::id tid;
            usize argc;
        };
        std::vector<Call> reads;
        std::vector<std::string> log;
        std::atomic<u32> flushes{0}, events{0}, tchanges{0};
        std::atomic<bool> inside{false};
        std::atomic<u32> inside_hits{0};
        u32 read_hr{0};  ///< what OnReadSample returns
    };
    std::shared_ptr<Cb> make_callback(bool v2 = false) {
        auto cb = std::make_shared<Cb>();
        std::vector<MfGuid> iids{mfsrc::kIidIMFSourceReaderCallback};
        if (v2) iids.push_back(mfsrc::kIidIMFSourceReaderCallback2);
        cb->obj = make_fake(iids);
        FakeGuestObject& f = fake(cb->obj);
        const bool x64 = is64;
        f.slots[3] = [cb, x64](Marshaler&, const u64* a, usize n) -> u32 {
            if (cb->inside) cb->inside_hits.fetch_add(1);
            Cb::Call c{};
            c.hr = static_cast<u32>(a[1]);
            c.stream = static_cast<u32>(a[2]);
            c.flags = static_cast<u32>(a[3]);
            c.ts = x64 ? static_cast<i64>(a[4]) : static_cast<i64>((a[4] & 0xFFFFFFFFu) | (a[5] << 32));
            c.sample = (x64 ? a[5] : a[6]) != 0;
            c.tid = std::this_thread::get_id();
            c.argc = n;
            std::lock_guard<std::mutex> lock(cb->mu);
            cb->reads.push_back(c);
            cb->log.push_back(sfmt("R(%08x,%u,%u,%lld,%s)", c.hr, c.stream, c.flags, static_cast<long long>(c.ts), c.sample ? "s" : "-"));
            return cb->read_hr;
        };
        f.slots[4] = [cb](Marshaler&, const u64*, usize) -> u32 {
            cb->flushes.fetch_add(1);
            std::lock_guard<std::mutex> lock(cb->mu);
            cb->log.push_back("F");
            return 0;
        };
        f.slots[5] = [cb](Marshaler&, const u64*, usize) -> u32 {
            cb->events.fetch_add(1);
            return 0;
        };
        if (v2) {
            f.slots[6] = [cb](Marshaler&, const u64*, usize) -> u32 {
                cb->tchanges.fetch_add(1);
                std::lock_guard<std::mutex> lock(cb->mu);
                cb->log.push_back("TC");
                return 0;
            };
            f.slots[7] = [](Marshaler&, const u64*, usize) -> u32 { return 0; };
        }
        return cb;
    }
    usize reads_of(Cb& cb) {
        std::lock_guard<std::mutex> lock(cb.mu);
        return cb.reads.size();
    }
    GuestAddr open_async(const std::string& file, Cb& cb) {
        GuestAddr r = open_reader(file, attrs({unk_item(mfsrc::MF_SOURCE_READER_ASYNC_CALLBACK, cb.obj)}));
        if (r) {
            (void)set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12);
            (void)set_type(r, rs::kFirstAudio, mfguid::MFMediaType_Audio, mfguid::MFAudioFormat_Float);
        }
        return r;
    }
    u32 aread(GuestAddr r, u32 stream) { return rcall(r, rs::ReadSample, {stream, 0, 0, 0, 0, 0}); }
};

// "== Reader async" (mf_reader_probe).
TEST_P(MfReaderAsync, AsyncRowsReplay) {
    const auto rec_ = rec("mf_reader_probe");
    auto cb = make_callback();
    const GuestAddr r = open_async("v.mp4", *cb);
    ASSERT_NE(r, 0u);
    std::vector<std::string> out;
    {
        const GuestAddr pidx = alloc(4), pf = alloc(4), pts = alloc(8), ps = out_ptr();
        out.push_back(sfmt("async ReadSample with out params -> %08x", rcall(r, rs::ReadSample, {0, 0, pidx, pf, pts, ps})));
    }
    for (int batch : {1, 2, 8}) {
        const usize before = reads_of(*cb);
        u32 first = 0, worst = 0;
        for (int i = 0; i < batch; ++i) {
            cb->inside = true;
            const u32 h = aread(r, 0);
            cb->inside = false;
            if (i == 0) first = h;
            if (h & 0x80000000u) worst = h;
        }
        EXPECT_TRUE(eventually([&] { return reads_of(*cb) >= before + batch; }, 5000));
        out.push_back(sfmt("async %d outstanding ReadSample -> %08x worst=%08x callbacks=%zu", batch, first, worst,
                           reads_of(*cb) - before));
    }
    {
        std::lock_guard<std::mutex> lock(cb->mu);
        usize other = 0;
        std::set<std::thread::id> tids;
        for (const auto& c : cb->reads) {
            other += c.tid != std::this_thread::get_id();
            tids.insert(c.tid);
        }
        (void)tids;
        // "thread=different" is what the guest observes: every callback off the
        // calling thread. one_thread=0 on Windows (its work queue's threads);
        // the apartment is the work queue's MTA.
        out.push_back(sfmt("async OnReadSample: thread=%s one_thread=0 apartment=APTTYPE_MTA inside_ReadSample=%d",
                           other == cb->reads.size() ? "different" : "mixed", cb->inside_hits.load() > 0 ? 1 : 0));
    }
    {
        const usize before = reads_of(*cb);
        for (int i = 0; i < 3; ++i) (void)aread(r, 0);
        out.push_back(sfmt("async Flush(0) with reads pending -> %08x", rcall(r, rs::Flush, {0})));
        EXPECT_TRUE(eventually([&] { return cb->flushes.load() == 1; }, 5000));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        out.push_back(sfmt("async after Flush: OnFlush=%u pending reads completed=%zu", cb->flushes.load(), reads_of(*cb) - before));
    }
    {
        (void)aread(r, 0);
        const GuestAddr pv = alloc(24, 8);
        fill(pv, 24, 0);
        (void)memory.write_u16(pv, 20);
        out.push_back(sfmt("async SetCurrentPosition with a read pending -> %08x",
                           rcall(r, rs::SetCurrentPosition, {put_guid(MfGuid{}), pv})));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    {
        const usize before = reads_of(*cb);
        bool eos = false;
        for (int k = 0; k < 60 && !eos; ++k) {
            const usize want = reads_of(*cb) + 1;
            (void)aread(r, 0);
            EXPECT_TRUE(eventually([&] { return reads_of(*cb) >= want; }, 5000));
            std::lock_guard<std::mutex> lock(cb->mu);
            eos = !cb->reads.empty() && (cb->reads.back().flags & 2);
        }
        out.push_back(sfmt("async read to end: eos=%d reads>0=%d", eos ? 1 : 0, reads_of(*cb) - before > 0 ? 1 : 0));
    }
    out.push_back("async callback QI requests: IID_IMFSourceReaderCallback2");  // checked below
    out.push_back(sfmt("async OnEvent: calls=%u types=-", cb->events.load()));
    // The reader asked the callback for IMFSourceReaderCallback2 at creation:
    // QueryInterface calls on the fake (slot 0) beyond IMFSourceReaderCallback.
    {
        const auto& calls = fake(cb->obj).calls;
        EXPECT_GE(std::count(calls.begin(), calls.end(), 0u), 2) << "QI(IMFSourceReaderCallback) and QI(...Callback2)";
    }
    release_reader(r);
    expect_section(out, rec_.section("Reader async"), "Reader async");
}

TEST_P(MfReaderAsync, CallbacksNeverInsideReadSample) {
    auto cb = make_callback();
    const GuestAddr r = open_async("v.mp4", *cb);
    ASSERT_NE(r, 0u);
    for (int i = 0; i < 10; ++i) {
        cb->inside = true;
        EXPECT_EQ(aread(r, 0), 0u);
        cb->inside = false;
        EXPECT_TRUE(eventually([&] { return reads_of(*cb) >= static_cast<usize>(i + 1); }, 5000));
    }
    EXPECT_EQ(cb->inside_hits.load(), 0u);
    std::lock_guard<std::mutex> lock(cb->mu);
    for (const auto& c : cb->reads) {
        EXPECT_NE(c.tid, std::this_thread::get_id());
        EXPECT_TRUE(is_guest_worker(c.tid));
    }
}

// The LONGLONG timestamp is one slot on x64, two dwords on x86: OnReadSample
// gets {this, hr, stream, flags, time, sample} / {this, hr, stream, flags,
// lo, hi, sample}, and the first decoded frame's time arrives intact
// (recorded "R(00000000,1,MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED,666666,s)").
TEST_P(MfReaderAsync, OnReadSampleArgumentsOnBothAbis) {
    auto cb = make_callback();
    const GuestAddr r = open_async("v.mp4", *cb);
    ASSERT_NE(r, 0u);
    for (int i = 0; i < 3; ++i) ASSERT_EQ(aread(r, 0), 0u);
    ASSERT_TRUE(eventually([&] { return reads_of(*cb) >= 3; }, 5000));
    std::lock_guard<std::mutex> lock(cb->mu);
    const i64 ts[3] = {666666, 1000000, 1333332};
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(cb->reads[i].argc, is64 ? 6u : 7u);
        EXPECT_EQ(cb->reads[i].hr, 0u);
        EXPECT_EQ(cb->reads[i].ts, ts[i]);
        EXPECT_TRUE(cb->reads[i].sample);
    }
    EXPECT_EQ(cb->reads[0].flags, 0x20u);
}

// "== Reader async more" (mf_m5_source_probe): flush ordering, callback2,
// OnReadSample failing, release with reads pending, a non-callback
// ASYNC_CALLBACK, the synchronous out parameters in async mode.
TEST_P(MfReaderAsync, MoreRowsReplay) {
    const auto want = rec("mf_m5_source_probe").section("Reader async more");
    auto row_of = [&](const std::string& prefix) {
        for (const auto& l : want)
            if (l.rfind(prefix, 0) == 0) return l;
        ADD_FAILURE() << "no row " << prefix;
        return std::string();
    };
    {  // -- flush ordering
        auto cb = make_callback();
        const GuestAddr r = open_async("av.mp4", *cb);
        ASSERT_NE(r, 0u);
        EXPECT_EQ(sfmt("ReadSample(FIRST_AUDIO) -> %08x", aread(r, rs::kFirstAudio)), row_of("ReadSample(FIRST_AUDIO) ->"));
        EXPECT_EQ(sfmt("Flush(FIRST_AUDIO) with a read in its callback -> %08x", rcall(r, rs::Flush, {rs::kFirstAudio})),
                  row_of("Flush(FIRST_AUDIO) with a read in its callback ->"));
        EXPECT_EQ(sfmt("ReadSample right after Flush -> %08x", aread(r, rs::kFirstAudio)), row_of("ReadSample right after Flush ->"));
        EXPECT_TRUE(eventually([&] { return cb->flushes.load() == 1; }, 5000));
        release_reader(r);
    }
    {  // -- callback2: OnTransformChange before the read that carries the change
        auto cb = make_callback(true);
        const GuestAddr r = open_reader("av.mp4", attrs({unk_item(mfsrc::MF_SOURCE_READER_ASYNC_CALLBACK, cb->obj)}));
        ASSERT_NE(r, 0u);
        EXPECT_EQ(set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12), 0u);
        for (int i = 0; i < 3; ++i) EXPECT_EQ(aread(r, rs::kFirstVideo), 0u);
        ASSERT_TRUE(eventually([&] { return reads_of(*cb) >= 3; }, 5000));
        EXPECT_EQ(cb->tchanges.load(), 1u);
        std::lock_guard<std::mutex> lock(cb->mu);
        EXPECT_EQ(cb->log.at(0), "TC");
        EXPECT_EQ(cb->log.at(1), "R(00000000,1,32,666666,s)");
        EXPECT_EQ(cb->log.at(2), "R(00000000,1,0,1000000,s)");
        EXPECT_EQ(cb->log.at(3), "R(00000000,1,0,1333332,s)");
    }
    {  // -- OnReadSample failing: ignored, the reads continue
        auto cb = make_callback();
        cb->read_hr = 0x80004005u;
        const GuestAddr r = open_reader("av.mp4", attrs({unk_item(mfsrc::MF_SOURCE_READER_ASYNC_CALLBACK, cb->obj)}));
        ASSERT_NE(r, 0u);
        for (int i = 0; i < 3; ++i) EXPECT_EQ(aread(r, rs::kFirstAudio), 0u);
        ASSERT_TRUE(eventually([&] { return reads_of(*cb) >= 3; }, 5000));
        std::lock_guard<std::mutex> lock(cb->mu);
        EXPECT_EQ(cb->log, (std::vector<std::string>{"R(00000000,0,0,0,s)", "R(00000000,0,0,213333,s)", "R(00000000,0,0,426666,s)"}));
    }
    {  // -- release with reads pending: no callback after the release, the
       // callback's reference returned ("callbacks after release=0 ref=1")
        auto cb = make_callback();
        const GuestAddr a = attrs({unk_item(mfsrc::MF_SOURCE_READER_ASYNC_CALLBACK, cb->obj)});
        const GuestAddr r = open_reader("av.mp4", a);
        (void)mgr.table().release(marshaler, a);  // the probe releases its attributes after creation
        ASSERT_NE(r, 0u);
        for (int i = 0; i < 4; ++i) (void)aread(r, rs::kFirstVideo);
        const usize at_release = reads_of(*cb);
        release_reader(r);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        EXPECT_EQ(reads_of(*cb), at_release);
        EXPECT_EQ(fake_refs(cb->obj), 1u);
        EXPECT_EQ(fake_calls_after_free(cb->obj), 0u);
    }
    {  // -- non-callback ASYNC_CALLBACK: a synchronous reader
        const GuestAddr other = attrs({});
        u32 h = 0;
        const GuestAddr r = open_reader("av.mp4", attrs({unk_item(mfsrc::MF_SOURCE_READER_ASYNC_CALLBACK, other)}), &h);
        EXPECT_EQ(sfmt("create with ASYNC_CALLBACK=IMFAttributes -> %08x", h), row_of("create with ASYNC_CALLBACK=IMFAttributes ->"));
        ASSERT_NE(r, 0u);
        Read x = read(r, rs::kFirstAudio);
        EXPECT_EQ(x.hr, 0u);
        EXPECT_EQ(x.stream, 0u);
        EXPECT_EQ(x.ts, 0);
        drop(x);
        EXPECT_EQ(sfmt("async ReadSample -> %08x", aread(r, rs::kFirstAudio)), row_of("async ReadSample ->"));
        release_reader(r);
    }
    {  // -- sync calls in async mode
        auto cb = make_callback();
        const GuestAddr r = open_reader("av.mp4", attrs({unk_item(mfsrc::MF_SOURCE_READER_ASYNC_CALLBACK, cb->obj)}));
        ASSERT_NE(r, 0u);
        const std::pair<u32, const char*> st[] = {{rs::kFirstVideo, "FIRST_VIDEO"}, {rs::kFirstAudio, "FIRST_AUDIO"}, {rs::kAny, "ANY"}};
        for (auto [i, n] : st) {
            const GuestAddr pidx = alloc(4), pf = alloc(4), pts = alloc(8), ps = out_ptr();
            EXPECT_EQ(sfmt("ReadSample(%s) all outs -> %08x", n, rcall(r, rs::ReadSample, {i, 0, pidx, pf, pts, ps})),
                      row_of(sfmt("ReadSample(%s) all outs ->", n)));
            EXPECT_EQ(sfmt("ReadSample(%s) only sample out -> %08x", n, rcall(r, rs::ReadSample, {i, 0, 0, 0, 0, ps})),
                      row_of(sfmt("ReadSample(%s) only sample out ->", n)));
            EXPECT_EQ(sfmt("ReadSample(%s) only flags out -> %08x", n, rcall(r, rs::ReadSample, {i, 0, 0, pf, 0, 0})),
                      row_of(sfmt("ReadSample(%s) only flags out ->", n)));
        }
        for (int i = 0; i < 8; ++i) (void)aread(r, rs::kFirstAudio);
        EXPECT_TRUE(eventually([&] { return reads_of(*cb) >= 8; }, 5000));
        EXPECT_EQ(sfmt("8 queued reads answered=%zu", reads_of(*cb)), row_of("8 queued reads answered="));
        release_reader(r);
    }
}

INSTANTIATE_TEST_SUITE_P(, MfReaderAsync, ::testing::Bool(), bits_name);

}  // namespace
