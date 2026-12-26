// Stream descriptors (with their media type handler) and presentation
// descriptors, replaying mf_platform_probe{64,32}.expected
// ("IMFStreamDescriptor", "IMFMediaTypeHandler", "IMFPresentationDescriptor";
// tools/oracle_probe/mf_platform_probe.c probe_descriptors).
#include "mf_platform_fixture.hpp"
#include "mf_oracle_replay.hpp"

#include <cstdio>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

constexpr MfGuid MF_MT_MAJOR_TYPE = mf_guid(0x48eba18e, 0xf8c9, 0x4687, 0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f);
constexpr MfGuid MF_MT_SUBTYPE = mf_guid(0xf7e34c9a, 0x42e8, 0x4714, 0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5);
constexpr MfGuid MF_MT_FRAME_SIZE = mf_guid(0x1652c33d, 0xd6b2, 0x4012, 0xb8, 0x34, 0x72, 0x03, 0x08, 0x49, 0xa3, 0x7d);
constexpr MfGuid MF_PD_DURATION = mf_guid(0x6c990d33, 0xbb8e, 0x477a, 0x85, 0x98, 0x0d, 0x5d, 0x96, 0xfc, 0xd8, 0x8a);
constexpr MfGuid MFMediaType_Video = mf_guid(0x73646976, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
constexpr MfGuid K_U32 = mf_guid(0x7a1d0001, 0x1111, 0x4a4a, 0x9b, 0x9b, 1, 2, 3, 4, 5, 0x01);
MfGuid video_sub(u32 fourcc) { return mf_guid(fourcc, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71); }

enum : u32 { GetStreamIdentifier = 33, GetMediaTypeHandler = 34 };
enum : u32 { IsMediaTypeSupported = 3, GetMediaTypeCount, GetMediaTypeByIndex, SetCurrentMediaType,
             GetCurrentMediaType, GetMajorType };
enum : u32 { GetStreamDescriptorCount = 33, GetStreamDescriptorByIndex, SelectStream, DeselectStream, Clone };

class MfDescriptorsTest : public MfPlatformFixture {
protected:
    Recording rec() const { return Recording::load("mf_platform_probe", is64 ? 64 : 32); }
    /// mf_platform_probe.c video_type(sub, w, h).
    GuestAddr video_type(u32 fourcc, u32 w, u32 h) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::MediaType, out), S_OK_HR);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
        auto o = mgr.table().find_as<MfAttributeObject>(t);
        o->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, MFMediaType_Video);
        o->attrs.set_guid(marshaler, MF_MT_SUBTYPE, video_sub(fourcc));
        if (w) o->attrs.set_u64(marshaler, MF_MT_FRAME_SIZE, (u64{w} << 32) | h);
        return t;
    }
    u32 refcount(MfIface i, GuestAddr p) { const u32 n = add_ref(i, p); (void)release(i, p); return n - 1; }
    GuestAddr array(std::vector<GuestAddr> v) {
        const GuestAddr a = alloc(v.size() * 8 + 8);
        for (usize i = 0; i < v.size(); ++i) EXPECT_TRUE(marshaler.write_ptr(a + i * ptr_size(), v[i]).is_ok());
        return a;
    }
    std::string state(GuestAddr out) { return untouched_ptr(out) ? "untouched" : rd_ptr(out) == 0 ? "null" : "set"; }
};

TEST_P(MfDescriptorsTest, StreamDescriptorAndHandlerRowsMatch) {
    const Recording r = rec();
    const GuestAddr t0 = video_type(kFourccNV12, 176, 144), t1 = video_type(kFourccYUY2, 176, 144);
    GuestAddr out = out_ptr();
    Row row = r.row("MFCreateStreamDescriptor(7, 0, NULL)");
    EXPECT_EQ(mgr.descriptors().create_stream_descriptor(marshaler, 7, 0, 0, out), row.hr);
    EXPECT_EQ(state(out), row.rest);
    EXPECT_EQ(r.fact("MFCreateStreamDescriptor(NULL out): "), "exception c0000005");
    (void)mgr.descriptors().create_stream_descriptor(marshaler, 1, 2, array({t0, t1}), 0);
    EXPECT_TRUE(pending_av());
    clear_pending();
    EXPECT_EQ(mgr.descriptors().create_stream_descriptor(marshaler, 1, 2, 0, out_ptr()), r.row("MFCreateStreamDescriptor(NULL array, count 2)").hr);
    // The probe's types[0] carries one extra reference here (refcount 2).
    (void)add_ref(MfIface::MediaType, t0);
    EXPECT_EQ(std::to_string(refcount(MfIface::MediaType, t0)), r.row("type refcount before").rest);
    out = out_ptr();
    EXPECT_EQ(mgr.descriptors().create_stream_descriptor(marshaler, 0xFFFFFFFFu, 2, array({t0, t1}), out),
              r.row("MFCreateStreamDescriptor(0xFFFFFFFF, 2, types)").hr);
    const GuestAddr sd = static_cast<GuestAddr>(rd_ptr(out));
    EXPECT_EQ(std::to_string(refcount(MfIface::MediaType, t0)), r.row("type refcount after").rest);
    const GuestAddr pid = alloc(4);
    EXPECT_EQ(hr(MfIface::StreamDescriptor, sd, GetStreamIdentifier, {pid}), r.row("GetStreamIdentifier").hr);
    EXPECT_EQ(std::to_string(rd32(pid)), r.row("GetStreamIdentifier").rest);
    for (const auto& [name, iid] : {std::pair{"IID_IMFAttributes", MfObjectTable::iid(MfIface::Attributes)},
                                    std::pair{"IID_IMFMediaTypeHandler", MfObjectTable::iid(MfIface::MediaTypeHandler)},
                                    std::pair{"IID_IMFStreamDescriptor", MfObjectTable::iid(MfIface::StreamDescriptor)}}) {
        auto [h, p] = qi(MfIface::StreamDescriptor, sd, iid);
        EXPECT_EQ(h, r.row(std::string("stream descriptor QI ") + name).hr) << name;
        if (h == S_OK_HR) (void)release(MfIface::StreamDescriptor, sd);
    }
    EXPECT_EQ(hr(MfIface::StreamDescriptor, sd, GetMediaTypeHandler, {0}), r.row("GetMediaTypeHandler(NULL)").hr);
    const GuestAddr h1o = out_ptr(), h2o = out_ptr();
    ASSERT_EQ(hr(MfIface::StreamDescriptor, sd, GetMediaTypeHandler, {h1o}), S_OK_HR);
    ASSERT_EQ(hr(MfIface::StreamDescriptor, sd, GetMediaTypeHandler, {h2o}), S_OK_HR);
    EXPECT_EQ(rd_ptr(h1o) == rd_ptr(h2o) ? "same" : "other", r.fact("GetMediaTypeHandler twice: "));
    const GuestAddr h = static_cast<GuestAddr>(rd_ptr(h1o));
    (void)release(MfIface::MediaTypeHandler, static_cast<GuestAddr>(rd_ptr(h2o)));
    for (const auto& [name, iid] : {std::pair{"IID_IMFStreamDescriptor", MfObjectTable::iid(MfIface::StreamDescriptor)},
                                    std::pair{"IID_IMFAttributes", MfObjectTable::iid(MfIface::Attributes)}}) {
        auto [hq, p] = qi(MfIface::MediaTypeHandler, h, iid);
        EXPECT_EQ(hq, r.row(std::string("media type handler QI ") + name).hr) << name;
        if (hq == S_OK_HR) { EXPECT_EQ(p, sd); (void)release(MfIface::StreamDescriptor, sd); }
    }
    // ---- IMFMediaTypeHandler
    const GuestAddr g = alloc(16);
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, GetMajorType, {g}), r.row("GetMajorType no current type").hr);
    EXPECT_EQ(memory.read_u32(g).value(), MFMediaType_Video.data1);
    const GuestAddr c = alloc(4);
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, GetMediaTypeCount, {c}), r.row("GetMediaTypeCount").hr);
    EXPECT_EQ(std::to_string(rd32(c)), r.row("GetMediaTypeCount").rest);
    out = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, GetMediaTypeByIndex, {0, out}), r.row("GetMediaTypeByIndex(0)").hr);
    EXPECT_EQ(rd_ptr(out) == t0 ? "same" : "other", r.row("GetMediaTypeByIndex(0)").rest);
    (void)release(MfIface::MediaType, t0);
    out = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, GetMediaTypeByIndex, {2, out}), r.row("GetMediaTypeByIndex(2) out of range").hr);
    EXPECT_EQ(state(out), r.row("GetMediaTypeByIndex(2) out of range").rest);
    out = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, GetCurrentMediaType, {out}), r.row("GetCurrentMediaType unset").hr);
    EXPECT_EQ(state(out), r.row("GetCurrentMediaType unset").rest);
    const GuestAddr other = video_type(kD3dfmtX8R8G8B8, 64, 64);
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, SetCurrentMediaType, {0}), r.row("SetCurrentMediaType(NULL)").hr);
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, SetCurrentMediaType, {other}), r.row("SetCurrentMediaType(foreign type)").hr);
    out = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, GetCurrentMediaType, {out}), r.row("GetCurrentMediaType after foreign").hr);
    EXPECT_EQ(rd_ptr(out) == other ? "same" : "other", r.row("GetCurrentMediaType after foreign").rest);
    (void)release(MfIface::MediaType, other);
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, GetMajorType, {g}), r.row("GetMajorType with current type").hr);
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, SetCurrentMediaType, {t1}), r.row("SetCurrentMediaType(types[1])").hr);
    out = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, IsMediaTypeSupported, {t0, out}), r.row("IsMediaTypeSupported(exact types[0])").hr);
    EXPECT_EQ(state(out), r.row("IsMediaTypeSupported(exact types[0])").rest);
    const GuestAddr partial = video_type(kFourccNV12, 0, 0);
    out = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, IsMediaTypeSupported, {partial, out}), r.row("IsMediaTypeSupported(partial NV12)").hr);
    EXPECT_EQ(state(out), r.row("IsMediaTypeSupported(partial NV12)").rest);
    const GuestAddr mism = video_type(kD3dfmtR8G8B8, 176, 144);
    out = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, IsMediaTypeSupported, {mism, out}), r.row("IsMediaTypeSupported(mismatched subtype)").hr);
    EXPECT_EQ(state(out), r.row("IsMediaTypeSupported(mismatched subtype)").rest);
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, IsMediaTypeSupported, {t1, 0}), r.row("IsMediaTypeSupported(exact, NULL out)").hr);
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, IsMediaTypeSupported, {mism, 0}), r.row("IsMediaTypeSupported(mismatched, NULL out)").hr);
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, IsMediaTypeSupported, {0, 0}), r.row("IsMediaTypeSupported(NULL type)").hr);
    EXPECT_EQ(std::to_string(refcount(MfIface::MediaType, other)), r.row("other type refcount (held as current?)").rest);
    EXPECT_EQ(release(MfIface::MediaType, partial), 0u);
    EXPECT_EQ(release(MfIface::MediaType, mism), 0u);
    EXPECT_EQ(release(MfIface::MediaType, other), 0u);
    (void)release(MfIface::MediaTypeHandler, h);
    EXPECT_EQ(std::to_string(release(MfIface::StreamDescriptor, sd)), r.row("sd final Release").rest);
    EXPECT_EQ(std::to_string(refcount(MfIface::MediaType, t0)), r.row("type refcount after sd release").rest);
    (void)release(MfIface::MediaType, t0);
    EXPECT_EQ(release(MfIface::MediaType, t0), 0u);
    EXPECT_EQ(release(MfIface::MediaType, t1), 0u);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfDescriptorsTest, PresentationDescriptorRowsMatch) {
    const Recording r = rec();
    const GuestAddr t0 = video_type(kFourccNV12, 176, 144), t1 = video_type(kFourccYUY2, 176, 144);
    GuestAddr out = out_ptr();
    ASSERT_EQ(mgr.descriptors().create_stream_descriptor(marshaler, 0xFFFFFFFFu, 2, array({t0, t1}), out), S_OK_HR);
    const GuestAddr sd = static_cast<GuestAddr>(rd_ptr(out));
    out = out_ptr();
    ASSERT_EQ(mgr.descriptors().create_stream_descriptor(marshaler, 2, 1, array({t1}), out), S_OK_HR);
    const GuestAddr sd2 = static_cast<GuestAddr>(rd_ptr(out));
    // As in the probe, stream 0's handler has types[1] current.
    const GuestAddr ho = out_ptr();
    ASSERT_EQ(hr(MfIface::StreamDescriptor, sd, GetMediaTypeHandler, {ho}), S_OK_HR);
    ASSERT_EQ(hr(MfIface::MediaTypeHandler, static_cast<GuestAddr>(rd_ptr(ho)), SetCurrentMediaType, {t1}), S_OK_HR);
    (void)release(MfIface::MediaTypeHandler, static_cast<GuestAddr>(rd_ptr(ho)));

    out = out_ptr();
    Row row = r.row("MFCreatePresentationDescriptor(0, NULL)");
    EXPECT_EQ(mgr.descriptors().create_presentation_descriptor(marshaler, 0, 0, out), row.hr);
    EXPECT_EQ(state(out), row.rest);
    const GuestAddr empty = static_cast<GuestAddr>(rd_ptr(out));
    const GuestAddr n = alloc(4);
    EXPECT_EQ(hr(MfIface::PresentationDescriptor, empty, GetStreamDescriptorCount, {n}), S_OK_HR);
    EXPECT_EQ(std::to_string(rd32(n)), r.row("  GetStreamDescriptorCount").rest);
    EXPECT_EQ(release(MfIface::PresentationDescriptor, empty), 0u);
    EXPECT_EQ(r.fact("MFCreatePresentationDescriptor(2, NULL): "), "exception c0000005");
    (void)mgr.descriptors().create_presentation_descriptor(marshaler, 2, 0, out_ptr());
    EXPECT_TRUE(pending_av());
    clear_pending();
    EXPECT_EQ(std::to_string(refcount(MfIface::StreamDescriptor, sd)), r.row("stream descriptor refcount before").rest);
    out = out_ptr();
    EXPECT_EQ(mgr.descriptors().create_presentation_descriptor(marshaler, 2, array({sd, sd2}), out), r.row("MFCreatePresentationDescriptor(2, sds)").hr);
    const GuestAddr pd = static_cast<GuestAddr>(rd_ptr(out));
    EXPECT_EQ(std::to_string(refcount(MfIface::StreamDescriptor, sd)), r.row("stream descriptor refcount after").rest);
    EXPECT_EQ(hr(MfIface::PresentationDescriptor, pd, GetStreamDescriptorCount, {n}), r.row("GetStreamDescriptorCount").hr);
    EXPECT_EQ(std::to_string(rd32(n)), r.row("GetStreamDescriptorCount").rest);
    const GuestAddr sds[2] = {sd, sd2};
    const auto by_index = [&](GuestAddr p, u32 i) {
        const GuestAddr sel = alloc(4), o = out_ptr();
        (void)memory.write_u32(sel, 7);
        const u32 h = hr(MfIface::PresentationDescriptor, p, GetStreamDescriptorByIndex, {i, sel, o});
        const GuestAddr got = untouched_ptr(o) ? 0 : static_cast<GuestAddr>(rd_ptr(o));
        if (h == S_OK_HR) (void)release(MfIface::StreamDescriptor, got);
        return std::tuple{h, rd32(sel), got, untouched_ptr(o)};
    };
    for (u32 i = 0; i < 2; ++i) {
        auto [h, sel, got, unt] = by_index(pd, i);
        row = r.row("GetStreamDescriptorByIndex(" + std::to_string(i) + ")");
        EXPECT_EQ(h, row.hr);
        EXPECT_EQ("selected=" + std::to_string(sel) + " identity=" + (got == sds[i] ? "same" : "other"), row.rest);
    }
    {
        auto [h, sel, got, unt] = by_index(pd, 2);
        row = r.row("GetStreamDescriptorByIndex(2)");
        EXPECT_EQ(h, row.hr);
        EXPECT_EQ("selected=" + std::to_string(sel) + " out=" + (unt ? "untouched" : "set"), row.rest);
    }
    EXPECT_EQ(hr(MfIface::PresentationDescriptor, pd, SelectStream, {1}), r.row("SelectStream(1)").hr);
    EXPECT_EQ(hr(MfIface::PresentationDescriptor, pd, DeselectStream, {0}), r.row("DeselectStream(0)").hr);
    EXPECT_EQ(hr(MfIface::PresentationDescriptor, pd, SelectStream, {2}), r.row("SelectStream(2) out of range").hr);
    EXPECT_EQ(hr(MfIface::PresentationDescriptor, pd, DeselectStream, {2}), r.row("DeselectStream(2) out of range").hr);
    auto pdo = mgr.table().find_as<MfPresentationDescriptorObject>(pd);
    pdo->attrs.set_u64(marshaler, MF_PD_DURATION, 50000000);
    pdo->attrs.set_u32(marshaler, K_U32, 5);
    out = out_ptr();
    EXPECT_EQ(hr(MfIface::PresentationDescriptor, pd, Clone, {out}), r.row("Clone").hr);
    const GuestAddr clone = static_cast<GuestAddr>(rd_ptr(out));
    auto co = mgr.table().find_as<MfPresentationDescriptorObject>(clone);
    EXPECT_EQ("count=" + std::to_string(co->attrs.count()) + " equal=" +
                  (MfAttributeStore::compare(pdo->attrs, co->attrs, 2).value_or(false) ? "1" : "0"),
              r.fact("Clone attributes: "));
    for (u32 i = 0; i < 2; ++i) {
        auto [h, sel, got, unt] = by_index(clone, i);
        EXPECT_EQ("selected=" + std::to_string(sel) + " identity=" + (got == sds[i] ? "same" : "other"),
                  r.fact("Clone stream " + std::to_string(i) + ": "));
    }
    (void)hr(MfIface::PresentationDescriptor, clone, SelectStream, {0});
    EXPECT_EQ("selected=" + std::to_string(std::get<1>(by_index(pd, 0))),
              r.fact("original stream 0 after selecting it in the clone: "));
    EXPECT_EQ(release(MfIface::PresentationDescriptor, clone), 0u);
    EXPECT_EQ(qi(MfIface::PresentationDescriptor, pd, MfObjectTable::iid(MfIface::Attributes)).first,
              r.row("presentation descriptor QI IID_IMFAttributes").hr);
    (void)release(MfIface::PresentationDescriptor, pd);
    // Serialisation (the layout is Vitreo's; the recorded facts are pinned).
    const GuestAddr cb1 = alloc(4), b1 = out_ptr(), cb2 = alloc(4), b2 = out_ptr();
    const u32 h1 = mgr.descriptors().serialize(marshaler, pd, cb1, b1);
    const u32 h2 = mgr.descriptors().serialize(marshaler, pd, cb2, b2);
    const bool det = h2 == S_OK_HR && rd32(cb1) == rd32(cb2) &&
                     read_bytes(static_cast<GuestAddr>(rd_ptr(b1)), rd32(cb1)) == read_bytes(static_cast<GuestAddr>(rd_ptr(b2)), rd32(cb2));
    char hx[16];
    std::snprintf(hx, sizeof hx, "%08x", h1);
    EXPECT_EQ(std::string("MFSerializePresentationDescriptor -> ") + hx + " size>0=" + (rd32(cb1) > 0 ? "1" : "0") +
                  " deterministic=" + (det ? "1" : "0"),
              r.row("MFSerializePresentationDescriptor").line);
    out = out_ptr();
    EXPECT_EQ(mgr.descriptors().deserialize(marshaler, rd32(cb1), static_cast<GuestAddr>(rd_ptr(b1)), out),
              r.row("MFDeserializePresentationDescriptor").hr);
    const GuestAddr back = static_cast<GuestAddr>(rd_ptr(out));
    auto bo = mgr.table().find_as<MfPresentationDescriptorObject>(back);
    ASSERT_TRUE(bo);
    const auto bs = bo->streams();
    EXPECT_EQ("streams=" + std::to_string(bs.size()) + " attrs=" + std::to_string(bo->attrs.count()) + " attrs_equal=" +
                  (MfAttributeStore::compare(pdo->attrs, bo->attrs, 2).value_or(false) ? "1" : "0"),
              r.fact("round trip: "));
    const GuestAddr ref_types[2] = {t0, t1};
    for (u32 i = 0; i < bs.size(); ++i) {
        auto s = mgr.table().find_as<MfStreamDescriptorObject>(bs[i].sd);
        ASSERT_TRUE(s);
        u32 flags = 0;
        auto a = mgr.table().find_as<MfAttributeObject>(s->types()[0]);
        auto e = mgr.table().find_as<MfAttributeObject>(ref_types[i]);
        (void)mf_media_type_equal_flags(a->attrs.items(), e->attrs.items(), flags);
        char cur[16];
        std::snprintf(cur, sizeof cur, "%08x", s->current() ? 0u : 0xC00D36B6u);
        char fl[16];
        std::snprintf(fl, sizeof fl, "0x%x", flags);
        EXPECT_EQ("id=" + std::to_string(s->id()) + " selected=" + std::to_string(bs[i].selected ? 1 : 0) + " types=" +
                      std::to_string(s->types().size()) + " type0_isequal=" + fl + " current=" + cur +
                      " identity=" + (bs[i].sd == sds[i] ? "same" : "other"),
                  r.fact("round trip stream " + std::to_string(i) + ": "));
    }
    EXPECT_EQ(release(MfIface::PresentationDescriptor, back), 0u);
    EXPECT_EQ(mgr.descriptors().deserialize(marshaler, rd32(cb1) - 1, static_cast<GuestAddr>(rd_ptr(b1)), out_ptr()),
              r.row("MFDeserializePresentationDescriptor truncated by 1").hr);
    EXPECT_EQ(mgr.descriptors().deserialize(marshaler, 4, static_cast<GuestAddr>(rd_ptr(b1)), out_ptr()),
              r.row("MFDeserializePresentationDescriptor size 4").hr);
    EXPECT_EQ(std::to_string(release(MfIface::PresentationDescriptor, pd)), r.row("pd final Release").rest);
    EXPECT_EQ(std::to_string(refcount(MfIface::StreamDescriptor, sd)), r.row("stream descriptor refcount after pd release").rest);
    EXPECT_EQ(release(MfIface::StreamDescriptor, sd2), 0u);
    EXPECT_EQ(release(MfIface::StreamDescriptor, sd), 0u);
    EXPECT_EQ(release(MfIface::MediaType, t0), 0u);
    EXPECT_EQ(release(MfIface::MediaType, t1), 0u);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfDescriptorsTest, SerializesGuestImplementedDescriptorsLikeVitreos) {
    // Learn MFSerializePresentationDescriptor takes any
    // IMFPresentationDescriptor. A guest-implemented descriptor tree (PD ->
    // SD -> handler -> media types) serialises to the same bytes as the
    // equivalent Vitreo-made tree, read through the guest vtables.
    using Item = MfAttributeStore::Item;
    auto u32_item = [](const MfGuid& k, u32 v) { Item it; it.key = k; it.vt = kVtUi4; it.u32v = v; return it; };
    auto guid_item = [](const MfGuid& k, const MfGuid& v) { Item it; it.key = k; it.vt = kVtClsid; it.guid = v; return it; };
    auto u64_item = [](const MfGuid& k, u64 v) { Item it; it.key = k; it.vt = kVtUi8; it.u64v = v; return it; };
    // Vitreo's tree.
    const GuestAddr t0 = video_type(kFourccNV12, 176, 144);
    GuestAddr out = out_ptr();
    ASSERT_EQ(mgr.descriptors().create_stream_descriptor(marshaler, 9, 1, array({t0}), out), S_OK_HR);
    const GuestAddr sd = static_cast<GuestAddr>(rd_ptr(out));
    auto sdo = mgr.table().find_as<MfStreamDescriptorObject>(sd);
    sdo->attrs.set_u32(marshaler, K_U32, 4);
    out = out_ptr();
    ASSERT_EQ(mgr.descriptors().create_presentation_descriptor(marshaler, 1, array({sd}), out), S_OK_HR);
    const GuestAddr pd = static_cast<GuestAddr>(rd_ptr(out));
    mgr.table().find_as<MfPresentationDescriptorObject>(pd)->attrs.set_u64(marshaler, MF_PD_DURATION, 1234);
    EXPECT_EQ(hr(MfIface::PresentationDescriptor, pd, SelectStream, {0}), S_OK_HR);
    const GuestAddr cb1 = alloc(4), b1 = out_ptr();
    ASSERT_EQ(mgr.descriptors().serialize(marshaler, pd, cb1, b1), S_OK_HR);
    const auto want = read_bytes(static_cast<GuestAddr>(rd_ptr(b1)), rd32(cb1));
    // The guest's tree with the same content.
    const GuestAddr gt = make_fake_attributes({guid_item(MF_MT_MAJOR_TYPE, MFMediaType_Video),
                                              guid_item(MF_MT_SUBTYPE, video_sub(kFourccNV12)),
                                              u64_item(MF_MT_FRAME_SIZE, (u64{176} << 32) | 144)});
    const GuestAddr gh = make_fake();
    fake(gh).slots[4] = [](Marshaler& m, const u64* a, usize) {  // GetMediaTypeCount
        return m.write_u32(static_cast<GuestAddr>(a[1]), 1).is_ok() ? S_OK_HR : E_POINTER_HR;
    };
    fake(gh).slots[5] = [this, gt](Marshaler& m, const u64* a, usize) {  // GetMediaTypeByIndex
        if (a[1] != 0) return 0xC00D36B9u;
        ++fake(gt).refs;
        return m.write_ptr(static_cast<GuestAddr>(a[2]), gt).is_ok() ? S_OK_HR : E_POINTER_HR;
    };
    fake(gh).slots[7] = [](Marshaler&, const u64*, usize) { return 0xC00D36B6u; };  // GetCurrentMediaType: MF_E_NOT_INITIALIZED
    const GuestAddr gsd = make_fake_attributes({u32_item(K_U32, 4)});
    fake(gsd).slots[33] = [](Marshaler& m, const u64* a, usize) {  // GetStreamIdentifier
        return m.write_u32(static_cast<GuestAddr>(a[1]), 9).is_ok() ? S_OK_HR : E_POINTER_HR;
    };
    fake(gsd).slots[34] = [this, gh](Marshaler& m, const u64* a, usize) {  // GetMediaTypeHandler
        ++fake(gh).refs;
        return m.write_ptr(static_cast<GuestAddr>(a[1]), gh).is_ok() ? S_OK_HR : E_POINTER_HR;
    };
    const GuestAddr gpd = make_fake_attributes({u64_item(MF_PD_DURATION, 1234)});
    fake(gpd).slots[33] = [](Marshaler& m, const u64* a, usize) {  // GetStreamDescriptorCount
        return m.write_u32(static_cast<GuestAddr>(a[1]), 1).is_ok() ? S_OK_HR : E_POINTER_HR;
    };
    fake(gpd).slots[34] = [this, gsd](Marshaler& m, const u64* a, usize) {  // GetStreamDescriptorByIndex
        if (a[1] != 0) return E_INVALIDARG_HR;
        ++fake(gsd).refs;
        (void)m.write_u32(static_cast<GuestAddr>(a[2]), 1);
        return m.write_ptr(static_cast<GuestAddr>(a[3]), gsd).is_ok() ? S_OK_HR : E_POINTER_HR;
    };
    const GuestAddr cb2 = alloc(4), b2 = out_ptr();
    ASSERT_EQ(mgr.descriptors().serialize(marshaler, gpd, cb2, b2), S_OK_HR);
    EXPECT_EQ(read_bytes(static_cast<GuestAddr>(rd_ptr(b2)), rd32(cb2)), want);
    // Every interface the serialiser obtained was released again.
    for (GuestAddr g : {gt, gh, gsd, gpd}) EXPECT_EQ(fake_refs(g), 1u) << std::hex << g;
    EXPECT_EQ(release(MfIface::PresentationDescriptor, pd), 0u);
    EXPECT_EQ(release(MfIface::StreamDescriptor, sd), 0u);
    EXPECT_EQ(release(MfIface::MediaType, t0), 0u);
}

TEST_P(MfDescriptorsTest, CompareAndIsEqualReadGuestImplementedAttributes) {
    // Learn IMFAttributes::Compare / IMFMediaType::IsEqual take any
    // implementation: a guest's is read through GetCount / GetItemByIndex.
    using Item = MfAttributeStore::Item;
    auto guid_item = [](const MfGuid& k, const MfGuid& v) { Item it; it.key = k; it.vt = kVtClsid; it.guid = v; return it; };
    auto u64_item = [](const MfGuid& k, u64 v) { Item it; it.key = k; it.vt = kVtUi8; it.u64v = v; return it; };
    const GuestAddr t = video_type(kFourccNV12, 176, 144);
    const GuestAddr g = make_fake_attributes({guid_item(MF_MT_MAJOR_TYPE, MFMediaType_Video),
                                             guid_item(MF_MT_SUBTYPE, video_sub(kFourccNV12)),
                                             u64_item(MF_MT_FRAME_SIZE, (u64{176} << 32) | 144)});
    const GuestAddr pb = alloc(4);
    EXPECT_EQ(hr(MfIface::MediaType, t, 6, {g, 2, pb}), S_OK_HR);  // Compare(MF_ATTRIBUTES_MATCH_ALL_ITEMS)
    EXPECT_EQ(rd32(pb), 1u);
    const GuestAddr pf = alloc(4);
    EXPECT_EQ(hr(MfIface::MediaType, t, 35, {g, pf}), S_OK_HR);  // IsEqual
    EXPECT_EQ(rd32(pf), 0xFu);
    const GuestAddr g2 = make_fake_attributes({guid_item(MF_MT_MAJOR_TYPE, MFMediaType_Video)});
    EXPECT_EQ(hr(MfIface::MediaType, t, 6, {g2, 2, pb}), S_OK_HR);
    EXPECT_EQ(rd32(pb), 0u);
    EXPECT_EQ(hr(MfIface::MediaType, t, 6, {g2, 1, pb}), S_OK_HR);  // MF_ATTRIBUTES_MATCH_THEIR_ITEMS
    EXPECT_EQ(rd32(pb), 1u);
    EXPECT_EQ(release(MfIface::MediaType, t), 0u);
    EXPECT_TRUE(task_live.empty());
}

INSTANTIATE_TEST_SUITE_P(, MfDescriptorsTest, ::testing::Bool(), bits_name);

} // namespace
