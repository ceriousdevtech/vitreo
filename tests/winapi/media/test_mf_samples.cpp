// IMFSample / IMFTrackedSample and IMFCollection, replaying
// mf_core_probe{64,32}.expected ("IMFSample", "IMFTrackedSample",
// "IMFCollection ..." rows; tools/oracle_probe/mf_core_probe.c).
#include "mf_platform_fixture.hpp"
#include "mf_oracle_replay.hpp"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

enum : u32 { SetUINT32 = 21, SetUINT64 = 22, SetUnknown = 27, GetUINT32 = 7, GetUINT64 = 8,
             GetItemType = 4, DeleteItem = 19, GetCount = 30 };
enum : u32 { GetSampleFlags = 33, SetSampleFlags, GetSampleTime, SetSampleTime, GetSampleDuration,
             SetSampleDuration, GetBufferCount, GetBufferByIndex, ConvertToContiguousBuffer, AddBuffer,
             RemoveBufferByIndex, RemoveAllBuffers, GetTotalLength, CopyToBuffer };
enum : u32 { Lock = 3, Unlock = 4, GetCurrentLength = 5, SetCurrentLength = 6, GetMaxLength = 7 };

// SDK mfapi.h sample attribute GUIDs.
constexpr MfGuid MFSampleExtension_CleanPoint = mf_guid(0x9cdf01d8, 0xa0f0, 0x43ba, 0xb0, 0x77, 0xea, 0xa0, 0x6c, 0xbd, 0x72, 0x8a);
constexpr MfGuid MFSampleExtension_Discontinuity = mf_guid(0x9cdf01d9, 0xa0f0, 0x43ba, 0xb0, 0x77, 0xea, 0xa0, 0x6c, 0xbd, 0x72, 0x8a);
constexpr MfGuid MFSampleExtension_DecodeTimestamp = mf_guid(0x73a954d4, 0x09e2, 0x4861, 0xbe, 0xfc, 0x94, 0xbd, 0x97, 0xc0, 0x8e, 0x6e);
constexpr MfGuid MFSampleExtension_Token = mf_guid(0x8294da66, 0xf328, 0x4805, 0xb5, 0x51, 0x00, 0xde, 0xb4, 0xc5, 0x7a, 0x61);
constexpr MfGuid MFSampleExtension_Interlaced = mf_guid(0xb1d5830a, 0xdeb8, 0x40e3, 0x90, 0xfa, 0x38, 0x99, 0x43, 0x71, 0x64, 0x61);
// mfidl.h IMFDesiredSample.
constexpr MfGuid IID_IMFDesiredSample = mf_guid(0x56c294d0, 0x753e, 0x4260, 0x8d, 0x61, 0xa3, 0xd8, 0x82, 0x0b, 0x1d, 0x54);

class MfSampleTest : public MfPlatformFixture {
protected:
    Recording rec() const { return Recording::load("mf_core_probe", is64 ? 64 : 32); }
    GuestAddr make_sample() {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.samples().create(marshaler, out), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    /// mf_core_probe mem_buf(max, cur, fill).
    GuestAddr mem_buf(u32 max, u32 cur, u8 fill_v) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.buffers().create_memory(marshaler, max, out), S_OK_HR);
        const GuestAddr b = static_cast<GuestAddr>(rd_ptr(out));
        const GuestAddr pp = out_ptr();
        EXPECT_EQ(hr(MfIface::MediaBuffer, b, Lock, {pp, 0, 0}), S_OK_HR);
        if (max) fill(static_cast<GuestAddr>(rd_ptr(pp)), max, fill_v);
        EXPECT_EQ(hr(MfIface::MediaBuffer, b, Unlock), S_OK_HR);
        EXPECT_EQ(hr(MfIface::MediaBuffer, b, SetCurrentLength, {cur}), S_OK_HR);
        return b;
    }
    u32 refcount(MfIface i, GuestAddr p) {
        const u32 n = add_ref(i, p);
        (void)release(i, p);
        return n - 1;
    }
    std::string same(GuestAddr a, GuestAddr b) { return a == b ? "same" : "other"; }
    std::pair<u32, u64> out64(MfIface i, GuestAddr self, u32 slot, std::vector<u64> pre = {}) {
        const GuestAddr p = alloc(8);
        fill(p, 8, 0xCC);
        pre.push_back(p);
        const u32 h = hr(i, self, slot, pre);
        return {h, rd64(p)};
    }
    std::string i64s(u64 v) { return std::to_string(static_cast<i64>(v)); }
};

TEST_P(MfSampleTest, TimesAndFlagsMatchRecording) {
    const Recording r = rec();
    const GuestAddr s = make_sample();
    for (auto [slot, name] : {std::pair{GetSampleTime, "GetSampleTime unset"}, std::pair{GetSampleDuration, "GetSampleDuration unset"}}) {
        auto [h, v] = out64(MfIface::Sample, s, slot);
        EXPECT_EQ(h, r.row(name).hr);
        EXPECT_EQ(v == 0xCCCCCCCCCCCCCCCCull ? "untouched" : "written", r.row(name).rest);
    }
    const auto set64 = [&](u32 slot, i64 v) {
        std::vector<u64> a;
        push64(a, static_cast<u64>(v));
        return hr(MfIface::Sample, s, slot, a);
    };
    EXPECT_EQ(set64(SetSampleTime, 1000), r.row("SetSampleTime(1000)").hr);
    EXPECT_EQ(i64s(out64(MfIface::Sample, s, GetSampleTime).second), r.row("GetSampleTime (hns)").rest);
    EXPECT_EQ(set64(SetSampleTime, -5000), r.row("SetSampleTime(-5000)").hr);
    EXPECT_EQ(i64s(out64(MfIface::Sample, s, GetSampleTime).second), r.row("GetSampleTime negative (hns)").rest);
    EXPECT_EQ(set64(SetSampleDuration, 333333), r.row("SetSampleDuration(333333)").hr);
    EXPECT_EQ(i64s(out64(MfIface::Sample, s, GetSampleDuration).second), r.row("GetSampleDuration (hns)").rest);
    EXPECT_EQ(set64(SetSampleDuration, -1), r.row("SetSampleDuration(-1)").hr);
    EXPECT_EQ(i64s(out64(MfIface::Sample, s, GetSampleDuration).second), r.row("GetSampleDuration after -1 (hns)").rest);
    // A value whose high dword matters on x86 (two stack slots).
    EXPECT_EQ(set64(SetSampleTime, 0x123456789AB), S_OK_HR);
    EXPECT_EQ(out64(MfIface::Sample, s, GetSampleTime).second, 0x123456789ABull);
    EXPECT_EQ(std::to_string(static_cast<u32>(out64(MfIface::Sample, s, GetSampleFlags).second)), r.row("GetSampleFlags initial").rest);
    EXPECT_EQ(hr(MfIface::Sample, s, SetSampleFlags, {0xFFFFFFFFu}), r.row("SetSampleFlags(0xFFFFFFFF)").hr);
    EXPECT_EQ(std::to_string(static_cast<u32>(out64(MfIface::Sample, s, GetSampleFlags).second)), r.row("GetSampleFlags after 0xFFFFFFFF").rest);
    EXPECT_EQ(hr(MfIface::Sample, s, SetSampleFlags, {0}), r.row("SetSampleFlags(0)").hr);
    EXPECT_EQ(release(MfIface::Sample, s), 0u);
}

TEST_P(MfSampleTest, BufferListMatchesRecording) {
    const Recording r = rec();
    const GuestAddr s = make_sample();
    EXPECT_EQ(std::to_string(static_cast<u32>(out64(MfIface::Sample, s, GetBufferCount).second)), r.row("GetBufferCount empty").rest);
    GuestAddr out = out_ptr();
    EXPECT_EQ(hr(MfIface::Sample, s, GetBufferByIndex, {0, out}), r.row("GetBufferByIndex(0) empty").hr);
    EXPECT_EQ(untouched_ptr(out) ? "untouched" : "set", r.row("GetBufferByIndex(0) empty").rest);
    EXPECT_EQ(std::to_string(static_cast<u32>(out64(MfIface::Sample, s, GetTotalLength).second)), r.row("GetTotalLength empty").rest);
    out = out_ptr();
    EXPECT_EQ(hr(MfIface::Sample, s, ConvertToContiguousBuffer, {out}), r.row("ConvertToContiguousBuffer 0 buffers").hr);
    EXPECT_EQ(untouched_ptr(out) ? "untouched" : "set", r.row("ConvertToContiguousBuffer 0 buffers").rest);
    EXPECT_EQ(hr(MfIface::Sample, s, AddBuffer, {0}), r.row("AddBuffer(NULL)").hr);
    const GuestAddr one = mem_buf(16, 10, 1);
    ASSERT_EQ(hr(MfIface::Sample, s, AddBuffer, {one}), S_OK_HR);
    out = out_ptr();
    EXPECT_EQ(hr(MfIface::Sample, s, ConvertToContiguousBuffer, {out}), r.row("ConvertToContiguousBuffer 1 buffer identity").hr);
    EXPECT_EQ(same(static_cast<GuestAddr>(rd_ptr(out)), one), r.row("ConvertToContiguousBuffer 1 buffer identity").rest);
    EXPECT_EQ(std::to_string(static_cast<u32>(out64(MfIface::Sample, s, GetBufferCount).second)), r.row("GetBufferCount after convert 1").rest);
    (void)release(MfIface::MediaBuffer, one);  // the reference Convert returned
    EXPECT_EQ(hr(MfIface::Sample, s, RemoveAllBuffers), S_OK_HR);
    EXPECT_EQ(std::to_string(refcount(MfIface::MediaBuffer, one)), r.row("refcount of a released buffer after RemoveAllBuffers").rest);
    EXPECT_EQ(release(MfIface::MediaBuffer, one), 0u);
    EXPECT_EQ(release(MfIface::Sample, s), 0u);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfSampleTest, ConvertAndCopyMatchRecording) {
    const Recording r = rec();
    const GuestAddr s = make_sample();
    GuestAddr bs[3];
    const u32 lens[3] = {10, 20, 30};
    for (int i = 0; i < 3; ++i) {
        bs[i] = mem_buf(64, lens[i], static_cast<u8>(i + 1));
        ASSERT_EQ(hr(MfIface::Sample, s, AddBuffer, {bs[i]}), S_OK_HR);
    }
    EXPECT_EQ(std::to_string(refcount(MfIface::MediaBuffer, bs[0])), r.row("buffer refcount while held by sample").rest);
    EXPECT_EQ(std::to_string(static_cast<u32>(out64(MfIface::Sample, s, GetTotalLength).second)), r.row("GetTotalLength 10+20+30").rest);
    GuestAddr out = out_ptr();
    const u32 hc = hr(MfIface::Sample, s, ConvertToContiguousBuffer, {out});
    const GuestAddr got = static_cast<GuestAddr>(rd_ptr(out));
    u32 cur = static_cast<u32>(out64(MfIface::MediaBuffer, got, GetCurrentLength).second);
    u32 max = static_cast<u32>(out64(MfIface::MediaBuffer, got, GetMaxLength).second);
    EXPECT_EQ(hc, r.row("ConvertToContiguousBuffer 3 buffers").hr);
    EXPECT_EQ("identity=" + same(got, bs[0]) + " cur=" + std::to_string(cur) + " max=" + std::to_string(max),
              r.row("ConvertToContiguousBuffer 3 buffers").rest);
    const GuestAddr pp = out_ptr();
    ASSERT_EQ(hr(MfIface::MediaBuffer, got, Lock, {pp, 0, 0}), S_OK_HR);
    const GuestAddr p = static_cast<GuestAddr>(rd_ptr(pp));
    const auto at = [&](u32 o) { return std::to_string(memory.read_u8(p + o).value()); };
    EXPECT_EQ("first=" + at(0) + " at10=" + at(10) + " at30=" + at(30) + " last=" + at(59),
              r.fact("contiguous content: "));
    EXPECT_EQ(hr(MfIface::MediaBuffer, got, Unlock), S_OK_HR);
    EXPECT_EQ(std::to_string(static_cast<u32>(out64(MfIface::Sample, s, GetBufferCount).second)), r.row("GetBufferCount after convert 3").rest);
    out = out_ptr();
    EXPECT_EQ(hr(MfIface::Sample, s, ConvertToContiguousBuffer, {out}), r.row("ConvertToContiguousBuffer second call identity").hr);
    EXPECT_EQ(same(static_cast<GuestAddr>(rd_ptr(out)), got), r.row("ConvertToContiguousBuffer second call identity").rest);
    (void)release(MfIface::MediaBuffer, got);
    (void)release(MfIface::MediaBuffer, got);
    // The merged-away buffers lost the sample's reference.
    for (GuestAddr b : bs) EXPECT_EQ(refcount(MfIface::MediaBuffer, b), 1u);

    const GuestAddr shortb = mem_buf(59, 0, 0), exact = mem_buf(60, 0, 0);
    EXPECT_EQ(hr(MfIface::Sample, s, CopyToBuffer, {shortb}), r.row("CopyToBuffer short dest").hr);
    const u32 hx = hr(MfIface::Sample, s, CopyToBuffer, {exact});
    EXPECT_EQ(hx, r.row("CopyToBuffer exact dest cur").hr);
    EXPECT_EQ(std::to_string(static_cast<u32>(out64(MfIface::MediaBuffer, exact, GetCurrentLength).second)),
              r.row("CopyToBuffer exact dest cur").rest);
    EXPECT_EQ(hr(MfIface::Sample, s, CopyToBuffer, {0}), r.row("CopyToBuffer NULL").hr);
    EXPECT_FALSE(pending_av());
    for (GuestAddr b : {shortb, exact, bs[0], bs[1], bs[2]}) EXPECT_EQ(release(MfIface::MediaBuffer, b), 0u);
    EXPECT_EQ(hr(MfIface::Sample, s, RemoveBufferByIndex, {5}), r.row("RemoveBufferByIndex(5) out of range").hr);
    EXPECT_EQ(hr(MfIface::Sample, s, RemoveBufferByIndex, {0}), r.row("RemoveBufferByIndex(0)").hr);
    EXPECT_EQ(std::to_string(static_cast<u32>(out64(MfIface::Sample, s, GetBufferCount).second)), r.row("GetBufferCount after remove").rest);
    EXPECT_EQ(hr(MfIface::Sample, s, RemoveAllBuffers), r.row("RemoveAllBuffers").hr);
    EXPECT_EQ(std::to_string(static_cast<u32>(out64(MfIface::Sample, s, GetBufferCount).second)), r.row("GetBufferCount after RemoveAllBuffers").rest);
    EXPECT_EQ(release(MfIface::Sample, s), 0u);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
    EXPECT_TRUE(heap_live.empty());
}

TEST_P(MfSampleTest, AttributesAndQueryInterface) {
    const Recording r = rec();
    const GuestAddr s = make_sample();
    for (const auto& [name, iid] : {std::pair{"IID_IMFAttributes", MfObjectTable::iid(MfIface::Attributes)},
                                    std::pair{"IID_IMFTrackedSample", MfObjectTable::iid(MfIface::TrackedSample)},
                                    std::pair{"IID_IMFDesiredSample", IID_IMFDesiredSample}}) {
        auto [h, p] = qi(MfIface::Sample, s, iid);
        EXPECT_EQ(h, r.row(std::string("sample QI ") + name).hr) << name;
        if (h == S_OK_HR) {
            EXPECT_EQ(p, s);  // single inheritance: the same cell
            (void)release(MfIface::Sample, s);
        }
    }
    EXPECT_EQ(hr(MfIface::Sample, s, SetUINT32, {put_guid(MFSampleExtension_CleanPoint), 1}), r.row("SetUINT32(CleanPoint, 1)").hr);
    auto [h1, v1] = out64(MfIface::Sample, s, GetUINT32, {put_guid(MFSampleExtension_CleanPoint)});
    EXPECT_EQ(h1, r.row("GetUINT32(CleanPoint)").hr);
    EXPECT_EQ(std::to_string(static_cast<u32>(v1)), r.row("GetUINT32(CleanPoint)").rest);
    EXPECT_EQ(hr(MfIface::Sample, s, SetUINT32, {put_guid(MFSampleExtension_Discontinuity), 1}), r.row("SetUINT32(Discontinuity, 1)").hr);
    std::vector<u64> a{put_guid(MFSampleExtension_DecodeTimestamp)};
    push64(a, 400000);
    EXPECT_EQ(hr(MfIface::Sample, s, SetUINT64, a), r.row("SetUINT64(DecodeTimestamp, 400000)").hr);
    EXPECT_EQ(std::to_string(out64(MfIface::Sample, s, GetUINT64, {put_guid(MFSampleExtension_DecodeTimestamp)}).second),
              r.row("GetUINT64(DecodeTimestamp)").rest);
    EXPECT_EQ(hr(MfIface::Sample, s, SetUnknown, {put_guid(MFSampleExtension_Token), s}), r.row("SetUnknown(Token, sample)").hr);
    EXPECT_EQ(std::to_string(static_cast<u32>(out64(MfIface::Sample, s, GetItemType, {put_guid(MFSampleExtension_Token)}).second)),
              r.row("GetItemType(Token)").rest);
    auto [hi, vi] = out64(MfIface::Sample, s, GetUINT32, {put_guid(MFSampleExtension_Interlaced)});
    EXPECT_EQ(hi, r.row("GetUINT32(Interlaced) absent").hr);
    EXPECT_EQ(static_cast<u32>(vi) == 0xCCCCCCCCu ? "unchanged" : "written", r.row("GetUINT32(Interlaced) absent").rest);
    EXPECT_EQ(hr(MfIface::Sample, s, DeleteItem, {put_guid(MFSampleExtension_Token)}), S_OK_HR);
    EXPECT_EQ(std::to_string(static_cast<u32>(out64(MfIface::Sample, s, GetCount).second)), r.row("sample attrs count").rest);
    EXPECT_EQ(std::to_string(release(MfIface::Sample, s)), r.row("sample final Release").rest);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfSampleTest, TrackedQueryInterfaceAndSetAllocator) {
    const Recording r = rec();
    const GuestAddr out = out_ptr();
    EXPECT_EQ(mgr.samples().create_tracked(marshaler, out), r.row("MFCreateTrackedSample").hr);
    const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
    for (const auto& [name, iid] : {std::pair{"IID_IMFSample", MfObjectTable::iid(MfIface::Sample)},
                                    std::pair{"IID_IMFTrackedSample", MfObjectTable::iid(MfIface::TrackedSample)},
                                    std::pair{"IID_IMFDesiredSample", IID_IMFDesiredSample},
                                    std::pair{"IID_IMFAttributes", MfObjectTable::iid(MfIface::Attributes)}}) {
        auto [h, p] = qi(MfIface::TrackedSample, t, iid);
        EXPECT_EQ(h, r.row(std::string("tracked QI ") + name).hr) << name;
        if (h == S_OK_HR) (void)release(MfIface::TrackedSample, t);
    }
    const GuestAddr cb = make_fake({});
    const GuestAddr state = make_fake({});
    EXPECT_EQ(hr(MfIface::TrackedSample, t, 3, {cb, state}), r.row("SetAllocator(callback, state)").hr);
    EXPECT_EQ(hr(MfIface::TrackedSample, t, 3, {cb, state}), r.row("SetAllocator second").hr);
    EXPECT_EQ(fake_refs(cb), 2u);
    EXPECT_EQ(fake_refs(state), 2u);
    const GuestAddr o2 = out_ptr();
    ASSERT_EQ(mgr.samples().create_tracked(marshaler, o2), S_OK_HR);
    const GuestAddr t2 = static_cast<GuestAddr>(rd_ptr(o2));
    EXPECT_EQ(hr(MfIface::TrackedSample, t2, 3, {0, 0}), r.row("SetAllocator(NULL, NULL)").hr);
    EXPECT_EQ(std::to_string(release(MfIface::TrackedSample, t2)), r.row("Release with no allocator").rest);
    // The release-to-allocator contract is MfQueuesTest.TrackedSample*; here
    // only check every reference the armed sample held goes away.
    fake(cb).slots[4] = [](Marshaler&, const u64*, usize) { return S_OK_HR; };  // Invoke
    (void)release(MfIface::TrackedSample, t);
    EXPECT_TRUE(eventually([&] { return fake_refs(cb) == 1u && fake_refs(state) == 1u; }));
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; }));
}

INSTANTIATE_TEST_SUITE_P(, MfSampleTest, ::testing::Bool(), bits_name);

// ---- IMFCollection ------------------------------------------------------------

class MfCollectionTest : public MfPlatformFixture {};

TEST_P(MfCollectionTest, EveryRowMatches) {
    const Recording r = Recording::load("mf_core_probe", is64 ? 64 : 32);
    const auto attr = [&] {
        const GuestAddr o = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::Attributes, o), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(o));
    };
    const GuestAddr a1 = attr(), a2 = attr();
    GuestAddr out = out_ptr();
    EXPECT_EQ(mgr.collections().create(marshaler, out), r.row("MFCreateCollection").hr);
    const GuestAddr c = static_cast<GuestAddr>(rd_ptr(out));
    const auto count = [&] {
        const GuestAddr p = alloc(4);
        EXPECT_EQ(hr(MfIface::Collection, c, 3, {p}), S_OK_HR);
        return std::to_string(rd32(p));
    };
    const auto get = [&](u32 i, GuestAddr& p) {
        const GuestAddr o = out_ptr();
        const u32 h = hr(MfIface::Collection, c, 4, {i, o});
        p = untouched_ptr(o) ? ~GuestAddr{0} : static_cast<GuestAddr>(rd_ptr(o));
        return h;
    };
    const auto state = [](GuestAddr p) { return p == ~GuestAddr{0} ? "untouched" : p == 0 ? "null" : "set"; };
    EXPECT_EQ(count(), r.row("IMFCollection GetElementCount empty").rest);
    GuestAddr e = 0;
    EXPECT_EQ(get(0, e), r.row("IMFCollection GetElement(0) empty").hr);
    EXPECT_EQ(hr(MfIface::Collection, c, 5, {a1}), r.row("IMFCollection AddElement(a1)").hr);
    EXPECT_EQ(hr(MfIface::Collection, c, 5, {0}), r.row("IMFCollection AddElement(NULL)").hr);
    EXPECT_EQ(count(), r.row("IMFCollection GetElementCount after 2 adds").rest);
    EXPECT_EQ(get(1, e), r.row("IMFCollection GetElement(1) NULL slot").hr);
    EXPECT_EQ(state(e), r.row("IMFCollection GetElement(1) NULL slot").rest);
    EXPECT_EQ(get(0, e), r.row("IMFCollection GetElement(0)").hr);
    EXPECT_EQ(e == a1 ? "same" : "other", r.row("IMFCollection GetElement(0)").rest);
    (void)release(MfIface::Attributes, a1);
    EXPECT_EQ(hr(MfIface::Collection, c, 7, {5, a2}), r.row("IMFCollection InsertElementAt(5, a2) past end").hr);
    EXPECT_EQ(count(), r.row("IMFCollection GetElementCount after insert past end").rest);
    EXPECT_EQ(get(3, e), r.row("IMFCollection GetElement(3) gap slot").hr);
    EXPECT_EQ(state(e), r.row("IMFCollection GetElement(3) gap slot").rest);
    EXPECT_EQ(hr(MfIface::Collection, c, 7, {0, a2}), r.row("IMFCollection InsertElementAt(0, a2)").hr);
    EXPECT_EQ(get(1, e), r.row("IMFCollection GetElement(1) after insert at 0").hr);
    EXPECT_EQ(e == a1 ? "same" : "other", r.row("IMFCollection GetElement(1) after insert at 0").rest);
    (void)release(MfIface::Attributes, a1);
    out = out_ptr();
    EXPECT_EQ(hr(MfIface::Collection, c, 6, {0, out}), r.row("IMFCollection RemoveElement(0)").hr);
    EXPECT_EQ(rd_ptr(out) == a2 ? "same" : "other", r.row("IMFCollection RemoveElement(0)").rest);
    (void)release(MfIface::Attributes, a2);  // the reference RemoveElement handed over
    out = out_ptr();
    EXPECT_EQ(hr(MfIface::Collection, c, 6, {99, out}), r.row("IMFCollection RemoveElement(99)").hr);
    EXPECT_EQ(untouched_ptr(out) ? "untouched" : "set", r.row("IMFCollection RemoveElement(99)").rest);
    EXPECT_EQ(hr(MfIface::Collection, c, 8), r.row("IMFCollection RemoveAllElements").hr);
    EXPECT_EQ(count(), r.row("IMFCollection GetElementCount after RemoveAll").rest);
    const u32 refs = add_ref(MfIface::Attributes, a1) - 1;
    (void)release(MfIface::Attributes, a1);
    EXPECT_EQ(std::to_string(refs), r.row("a1 refcount after RemoveAll").rest);
    EXPECT_EQ(release(MfIface::Collection, c), 0u);
    EXPECT_EQ(release(MfIface::Attributes, a1), 0u);
    EXPECT_EQ(release(MfIface::Attributes, a2), 0u);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfCollectionTest, ReleaseDropsEveryHeldReference) {
    const GuestAddr f = make_fake({});
    const GuestAddr out = out_ptr();
    ASSERT_EQ(mgr.collections().create(marshaler, out), S_OK_HR);
    const GuestAddr c = static_cast<GuestAddr>(rd_ptr(out));
    for (int i = 0; i < 3; ++i) EXPECT_EQ(hr(MfIface::Collection, c, 5, {f}), S_OK_HR);
    EXPECT_EQ(fake_refs(f), 4u);
    EXPECT_EQ(release(MfIface::Collection, c), 0u);
    EXPECT_EQ(fake_refs(f), 1u);
}

INSTANTIATE_TEST_SUITE_P(, MfCollectionTest, ::testing::Bool(), bits_name);

} // namespace
