// IMFActivate for every transform registration kind and
// MFCreateTransformActivate, replayed against mf_video_mft_probe /
// mf_audio_mft_probe "<codec> identity" and mf_m2_registry_probe rows.
#include "mf_oracle_replay.hpp"
#include "mf_platform_fixture.hpp"
#include "mf_transform_labels.hpp"

#include "winapi/media/mfplat/mf_activate.hpp"
#include "winapi/media/mfplat/mf_transform_catalogue.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"

#include <future>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mft;

namespace {

constexpr u32 E_FAIL_HR = 0x80004005u;
constexpr MfGuid kProbeA = mf_guid(0x7a1c0310, 0x5555, 0x4e4e, 0x9f, 0x9f, 1, 2, 3, 4, 5, 0x0a);

class MfActivate : public MfPlatformFixture {
protected:
    void SetUp() override {
        MfPlatformFixture::SetUp();
        ASSERT_EQ(seed_inbox_transforms(*mgr.services().registry), 0u);
        iid_mft = put_guid(IID_IMFTransform);
        iid_unk = put_guid(kIID_IUnknown);
    }
    Recording video() const { return Recording::load("mf_video_mft_probe", is64 ? 64 : 32); }
    Recording m2() const { return Recording::load("mf_m2_registry_probe", is64 ? 64 : 32); }
    /// A host class that hands out new fake transforms (counted).
    void host_h264() {
        mgr.transforms().register_host_class(CLSID_CMSH264DecoderMFT, [this](Marshaler& m, const MfGuid&, GuestAddr out) {
            const GuestAddr f = make_fake({IID_IMFTransform});
            made.push_back(f);
            return m.write_ptr(out, f).is_ok() ? S_OK_HR : E_POINTER_HR;
        });
    }
    GuestAddr activate_for(const MftRegistration& r) {
        return mf_new_transform_activate(marshaler, mgr.runtime(), mgr.transforms(), r);
    }
    MftRegistration persistent(const MfGuid& cat, const MfGuid& clsid) {
        for (const auto& e : mgr.transforms().read_persistent(cat, !is64)) {
            if (e.clsid == clsid) return e;
        }
        ADD_FAILURE() << "not seeded";
        return {};
    }
    /// ActivateObject(IID_IMFTransform); returns {hr, object}.
    std::pair<u32, GuestAddr> activate(GuestAddr act, GuestAddr riid = 0) {
        const GuestAddr out = out_ptr();
        const u32 h = hr(MfIface::Activate, act, 33, {riid ? riid : iid_mft, out});
        return {h, static_cast<GuestAddr>(rd_ptr(out))};
    }
    void drop(GuestAddr obj) {
        if (obj != 0) (void)mgr.runtime().release(marshaler, obj);
    }
    GuestAddr make_unlock(std::shared_ptr<std::atomic<u32>> calls, std::shared_ptr<GuestAddr> arg, u32 result) {
        const GuestAddr u = make_fake({IID_IMFFieldOfUseMFTUnlock});
        fake(u).slots[3] = [calls, arg, result](Marshaler&, const u64* a, usize) {
            calls->fetch_add(1);
            *arg = static_cast<GuestAddr>(a[1]);
            return result;
        };
        return u;
    }
    /// SetUnknown(MFT_FIELDOFUSE_UNLOCK_Attribute, unlock) through the activate's vtable.
    void set_unlock(GuestAddr act, GuestAddr unlock) {
        ASSERT_EQ(hr(MfIface::Activate, act, 27, {put_guid(MFT_FIELDOFUSE_UNLOCK_Attribute), unlock}), S_OK_HR);
    }
    std::vector<MfGuid> keys_of(GuestAddr act) {
        const GuestAddr cnt = alloc(4);
        EXPECT_EQ(hr(MfIface::Activate, act, 30, {cnt}), S_OK_HR);
        std::vector<MfGuid> k;
        for (u32 i = 0; i < rd32(cnt); ++i) {
            const GuestAddr key = alloc(16), pv = alloc(24);
            fill(pv, 24, 0);
            EXPECT_EQ(hr(MfIface::Activate, act, 31, {i, key, pv}), S_OK_HR);
            MfGuid g;
            EXPECT_TRUE(MfAttributeStore::read_guid(marshaler, key, g));
            k.push_back(g);
        }
        return k;
    }
    GuestAddr iid_mft{0}, iid_unk{0};
    std::vector<GuestAddr> made;
};

TEST_P(MfActivate, IdentityRowsPerKind) {
    // ---- a COM-class (registry) activate: "H264 identity"
    {
        auto v = video();
        host_h264();
        const GuestAddr act = activate_for(persistent(MFT_CATEGORY_VIDEO_DECODER, CLSID_CMSH264DecoderMFT));
        ASSERT_NE(act, 0u);
        auto [h1, o1] = activate(act);
        EXPECT_EQ(h1, v.row("H264 ActivateObject").hr);
        auto [h2, o2] = activate(act);
        EXPECT_EQ(h2, v.row("H264 ActivateObject twice").hr);
        EXPECT_EQ(v.row("H264 ActivateObject twice").rest, "same");
        EXPECT_EQ(o1, o2);
        EXPECT_EQ(hr(MfIface::Activate, act, 35), v.row("H264 DetachObject").hr);
        auto [h3, o3] = activate(act);
        EXPECT_EQ(v.row("H264 ActivateObject after DetachObject").rest, "same");
        EXPECT_EQ(o3, o1);
        EXPECT_EQ(hr(MfIface::Activate, act, 34), v.row("H264 ShutdownObject").hr);
        auto [h4, o4] = activate(act);
        EXPECT_EQ(h4, v.row("H264 ActivateObject after ShutdownObject").hr);
        EXPECT_EQ(v.row("H264 ActivateObject after ShutdownObject").rest, "other");
        EXPECT_NE(o4, o1);
        drop(o1); drop(o2); drop(o3); drop(o4);
        EXPECT_EQ(release(MfIface::Activate, act), 0u);
        for (GuestAddr f : made) EXPECT_EQ(fake_refs(f), 0u);
        made.clear();
    }
    // ---- the packaged activate: "HEVC identity" / "== Packaged HEVC"
    {
        auto v = video();
        auto r = m2();
        mgr.transforms().register_packaged_host(u"Vitreo HEVC Video Decoder MFT",
                                                [this](Marshaler& m, const MfGuid&, GuestAddr out) {
                                                    const GuestAddr f = make_fake({IID_IMFTransform});
                                                    made.push_back(f);
                                                    return m.write_ptr(out, f).is_ok() ? S_OK_HR : E_POINTER_HR;
                                                });
        auto snap = mgr.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !is64);
        ASSERT_EQ(snap.packaged.size(), 1u);
        const GuestAddr act = activate_for(snap.packaged[0]);
        EXPECT_EQ(hr(MfIface::Activate, act, 34), r.row("HEVC ShutdownObject before activation").hr);
        EXPECT_EQ(hr(MfIface::Activate, act, 35), r.row("HEVC DetachObject before activation").hr);
        auto [h1, o1] = activate(act);
        EXPECT_EQ(h1, v.row("HEVC ActivateObject").hr);
        auto [h2, o2] = activate(act);
        EXPECT_EQ(o1, o2);  // "HEVC ActivateObject twice -> 00000000 same"
        EXPECT_EQ(hr(MfIface::Activate, act, 35), v.row("HEVC DetachObject").hr);
        EXPECT_EQ(hr(MfIface::Activate, act, 35), r.row("HEVC DetachObject twice").hr);
        auto [h3, o3] = activate(act);
        EXPECT_EQ(h3, v.row("HEVC ActivateObject after DetachObject").hr);
        EXPECT_NE(o3, o1);  // "... after DetachObject -> 00000000 other"
        EXPECT_EQ(hr(MfIface::Activate, act, 34), v.row("HEVC ShutdownObject").hr);
        EXPECT_EQ(hr(MfIface::Activate, act, 34), r.row("HEVC ShutdownObject twice").hr);
        auto [h4, o4] = activate(act);
        EXPECT_NE(o4, o3);  // "... after ShutdownObject -> 00000000 other"
        // "HEVC MF_TRANSFORM_FLAGS_Attribute after ActivateObject -> 00000000 MFT_ENUM_FLAG_SYNCMFT", "attrs grew: 0"
        auto obj = mgr.table().find_as<MfActivateObject>(act);
        ASSERT_TRUE(obj != nullptr);
        EXPECT_EQ(obj->attrs.get_u32(MF_TRANSFORM_FLAGS_Attribute).value_or(0), kMftEnumSync);
        EXPECT_EQ(obj->attrs.count(), 5u);
        drop(o1); drop(o2); drop(o3); drop(o4);
        EXPECT_EQ(release(MfIface::Activate, act), 0u);
        for (GuestAddr f : made) EXPECT_EQ(fake_refs(f), 0u);
        made.clear();
    }
    // ---- a class-factory (local) activate: "local factory-a ..." rows
    {
        auto r = m2();
        auto st = std::make_shared<FakeFactoryState>();
        st->instance_iids = {IID_IMFTransform};
        const GuestAddr fa = make_fake_factory(st);
        ASSERT_EQ(mgr.transforms().register_local(marshaler, fa, nullptr, MFT_CATEGORY_VIDEO_DECODER,
                                                  put_wstr(u"vitreo probe factory a"), 0, 0, 0, 0, 0),
                  S_OK_HR);
        const GuestAddr act = activate_for(mgr.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !is64).local.at(0));
        auto [h1, o1] = activate(act);
        // "local factory-a ActivateObject -> 00000000 CreateInstance calls=1 riid=IID_IUnknown"
        EXPECT_EQ(h1, r.row("local factory-a ActivateObject").hr);
        EXPECT_EQ(st->create_calls.load(), 1u);
        EXPECT_EQ(st->last_riid, kIID_IUnknown);
        auto [h2, o2] = activate(act);
        EXPECT_EQ(o1, o2);
        EXPECT_EQ(st->create_calls.load(), 1u);
        EXPECT_EQ(hr(MfIface::Activate, act, 35), r.row("local factory-a DetachObject").hr);
        const Row sd = r.row("local factory-a ShutdownObject");
        EXPECT_EQ(hr(MfIface::Activate, act, 34), sd.hr);
        EXPECT_EQ(sd.rest, "IMFShutdown QI calls=0 Shutdown calls=0");
        auto [h3, o3] = activate(act);
        EXPECT_EQ(o3, o1);  // "... after ShutdownObject -> 00000000 same CreateInstance calls=1"
        EXPECT_EQ(st->create_calls.load(), 1u);
        // "local factory-a object refs after two activations: 3" (the activate's and the client's two).
        ASSERT_EQ(st->made.size(), 1u);
        EXPECT_EQ(static_cast<long long>(fake_refs(st->made[0])) - 1,
                  std::stoll(r.fact("local factory-a object refs after two activations: ")));
        // "local factory-a last object refs after client release: 1": the activate holds it.
        drop(o1); drop(o2); drop(o3);
        EXPECT_EQ(fake_refs(st->made[0]), 1u);
        EXPECT_EQ(release(MfIface::Activate, act), 0u);
        EXPECT_EQ(fake_refs(st->made[0]), 0u);
        EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
        EXPECT_EQ(fake_refs(fa), 1u);
    }
    // ---- a by-CLSID local activate without a COM class: "local probe-a ..." rows
    {
        auto r = m2();
        ASSERT_EQ(mgr.transforms().register_local(marshaler, 0, &kProbeA, MFT_CATEGORY_VIDEO_DECODER, put_wstr(u"a"), 0, 0,
                                                  0, 0, 0),
                  S_OK_HR);
        const GuestAddr act = activate_for(mgr.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !is64).local.at(0));
        auto [h1, o1] = activate(act);
        EXPECT_EQ(h1, r.row("local probe-a ActivateObject (no COM class)").hr);
        EXPECT_EQ(o1, 0u);
        EXPECT_EQ(hr(MfIface::Activate, act, 35), r.row("local probe-a DetachObject").hr);
        EXPECT_EQ(hr(MfIface::Activate, act, 34), r.row("local probe-a ShutdownObject").hr);
        EXPECT_EQ(release(MfIface::Activate, act), 0u);
        EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
    }
}

TEST_P(MfActivate, TransformActivateRows) {
    auto r = m2();
    host_h264();
    const auto fresh = [&]() {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mf_create_transform_activate(marshaler, mgr.runtime(), mgr.transforms(), out),
                  r.row("MFCreateTransformActivate").hr);
        return static_cast<GuestAddr>(rd_ptr(out));
    };
    const auto set_guid = [&](GuestAddr act, const MfGuid& k, const MfGuid& v) {
        ASSERT_EQ(hr(MfIface::Activate, act, 24, {put_guid(k), put_guid(v)}), S_OK_HR);
    };
    EXPECT_EQ(mf_create_transform_activate(marshaler, mgr.runtime(), mgr.transforms(), 0),
              r.row("MFCreateTransformActivate(NULL)").hr);
    {
        const GuestAddr a = fresh();
        EXPECT_TRUE(keys_of(a).empty());  // "transform activate attrs count: 0"
        EXPECT_EQ(activate(a).first, r.row("transform activate ActivateObject without CLSID").hr);
        EXPECT_EQ(hr(MfIface::Activate, a, 35), r.row("transform activate DetachObject empty").hr);
        EXPECT_EQ(hr(MfIface::Activate, a, 34), r.row("transform activate ShutdownObject empty").hr);
        EXPECT_EQ(qi(MfIface::Activate, a, IID_IMFActivate).first, r.row("transform activate QI IID_IMFActivate").hr);
        auto [qh, qp] = qi(MfIface::Activate, a, MfObjectTable::iid(MfIface::Attributes));
        EXPECT_EQ(qh, r.row("transform activate QI IID_IMFAttributes").hr);
        (void)release(MfIface::Activate, qp);
        (void)release(MfIface::Activate, a);
    }
    enum : u32 { kCat = 1, kFlags = 2, kTypes = 4, kName = 8, kAllSix = 16, kLocal = 32, kUnknownIid = 64 };
    struct Case { const char* row; MfGuid clsid; u32 set; const char* nothing_held; };
    const Case cases[] = {
        {"transform activate CLSID_CMSH264DecoderMFT ActivateObject", CLSID_CMSH264DecoderMFT, 0,
         "transform activate CLSID_CMSH264DecoderMFT"},
        {"transform activate unregistered clsid ActivateObject", kProbeA, 0, "transform activate unregistered clsid"},
        {"transform activate CLSID_MSH265DecoderMFT ActivateObject", CLSID_MSH265DecoderMFT, 0,
         "transform activate CLSID_MSH265DecoderMFT"},
        {"transform activate H264 ActivateObject(IID_IUnknown)", CLSID_CMSH264DecoderMFT, kUnknownIid, nullptr},
        {"transform activate H264 CLSID+category ActivateObject", CLSID_CMSH264DecoderMFT, kCat, nullptr},
        {"transform activate H264 CLSID+flags ActivateObject", CLSID_CMSH264DecoderMFT, kFlags, nullptr},
        {"transform activate H264 CLSID+category+flags ActivateObject", CLSID_CMSH264DecoderMFT, kCat | kFlags, nullptr},
        {"transform activate H264 CLSID+types ActivateObject", CLSID_CMSH264DecoderMFT, kTypes, nullptr},
        {"transform activate H264 CLSID+category+flags+types ActivateObject", CLSID_CMSH264DecoderMFT,
         kCat | kFlags | kTypes, nullptr},
        {"transform activate H264 CLSID+name ActivateObject", CLSID_CMSH264DecoderMFT, kName, nullptr},
        {"transform activate H264 CLSID+all six ActivateObject", CLSID_CMSH264DecoderMFT, kAllSix, nullptr},
        {"transform activate H264 CLSID+MFT_PROCESS_LOCAL ActivateObject", CLSID_CMSH264DecoderMFT, kLocal, nullptr},
    };
    const GuestAddr types = put_bytes(mft_types_to_blob({{MFMediaType_Video, MFVideoFormat_H264}}));
    for (const auto& c : cases) {
        SCOPED_TRACE(c.row);
        const GuestAddr a = fresh();
        set_guid(a, MFT_TRANSFORM_CLSID_Attribute, c.clsid);
        const u32 set = c.set & kAllSix ? (kCat | kFlags | kTypes | kName) : c.set;
        if (set & kCat) set_guid(a, MF_TRANSFORM_CATEGORY_Attribute, MFT_CATEGORY_VIDEO_DECODER);
        if (set & kFlags) ASSERT_EQ(hr(MfIface::Activate, a, 21, {put_guid(MF_TRANSFORM_FLAGS_Attribute), 1}), S_OK_HR);
        if (set & kTypes) {
            ASSERT_EQ(hr(MfIface::Activate, a, 26, {put_guid(MFT_INPUT_TYPES_Attributes), types, 32}), S_OK_HR);
            if (c.set & kAllSix) ASSERT_EQ(hr(MfIface::Activate, a, 26, {put_guid(MFT_OUTPUT_TYPES_Attributes), types, 32}), S_OK_HR);
        }
        if (set & kName) ASSERT_EQ(hr(MfIface::Activate, a, 25, {put_guid(MFT_FRIENDLY_NAME_Attribute), put_wstr(u"n")}), S_OK_HR);
        if (set & kLocal) ASSERT_EQ(hr(MfIface::Activate, a, 21, {put_guid(MFT_PROCESS_LOCAL_Attribute), 1}), S_OK_HR);
        if (c.nothing_held) {
            EXPECT_EQ(hr(MfIface::Activate, a, 35), r.row(std::string(c.nothing_held) + " DetachObject (nothing held)").hr);
            EXPECT_EQ(hr(MfIface::Activate, a, 34), r.row(std::string(c.nothing_held) + " ShutdownObject (nothing held)").hr);
        }
        const Row want = r.row(c.row);
        auto [h, o] = activate(a, (c.set & kUnknownIid) ? iid_unk : 0);
        EXPECT_EQ(h, want.hr);
        EXPECT_EQ(o != 0, want.rest == "out=set");
        drop(o);
        EXPECT_EQ(hr(MfIface::Activate, a, 34), S_OK_HR);
        EXPECT_EQ(release(MfIface::Activate, a), 0u);
    }
    {
        // "transform activate CLSID stored as UINT32 ActivateObject -> c00d36bd out=null"
        const GuestAddr a = fresh();
        ASSERT_EQ(hr(MfIface::Activate, a, 21, {put_guid(MFT_TRANSFORM_CLSID_Attribute), 5}), S_OK_HR);
        EXPECT_EQ(activate(a).first, r.row("transform activate CLSID stored as UINT32 ActivateObject").hr);
        (void)release(MfIface::Activate, a);
    }
    {
        // "transform activate two creations: other"
        const GuestAddr a = fresh(), b = fresh();
        EXPECT_NE(a, b);
        (void)release(MfIface::Activate, a);
        (void)release(MfIface::Activate, b);
    }
    for (GuestAddr f : made) EXPECT_EQ(fake_refs(f), 0u);
}

TEST_P(MfActivate, AttributesInRecordedOrder) {
    auto v = video();
    const auto recorded_keys = [&](const std::string& prefix) {
        std::vector<MfGuid> k;
        for (const auto& row : v.rows_with_prefix(prefix)) {
            if (row.name.find(" count") != std::string::npos) continue;
            auto g = guid_of_label(row.name.substr(prefix.size()));
            if (g) k.push_back(*g);
        }
        return k;
    };
    const GuestAddr h264 = activate_for(persistent(MFT_CATEGORY_VIDEO_DECODER, CLSID_CMSH264DecoderMFT));
    // "video MFVideoFormat_H264 act 0 attrs count -> 00000000 6", keys in the recorded order.
    EXPECT_EQ(keys_of(h264), recorded_keys("video MFVideoFormat_H264 act 0 attrs "));
    EXPECT_EQ(keys_of(h264).size(), 6u);
    (void)release(MfIface::Activate, h264);
    // HEVC: the recording lists 14 attributes; nine are undocumented
    // package-identity attributes (in no SDK header) that Vitreo does not
    // reproduce. The five documented ones are present in recorded order.
    auto hevc_rec = recorded_keys("video MFVideoFormat_HEVC act 0 attrs ");
    std::vector<MfGuid> documented;
    for (const auto& g : hevc_rec) {
        if (g == MFT_FRIENDLY_NAME_Attribute || g == MFT_INPUT_TYPES_Attributes || g == MFT_OUTPUT_TYPES_Attributes ||
            g == MF_TRANSFORM_FLAGS_Attribute || g == MF_TRANSFORM_CATEGORY_Attribute)
            documented.push_back(g);
    }
    EXPECT_EQ(documented.size(), 5u);
    const GuestAddr hevc = activate_for(mgr.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !is64).packaged.at(0));
    EXPECT_EQ(keys_of(hevc), documented);
    (void)release(MfIface::Activate, hevc);
    // "local factory-a attrs count -> 00000000 3": PROCESS_LOCAL, FLAGS, CATEGORY.
    auto st = std::make_shared<FakeFactoryState>();
    ASSERT_EQ(mgr.transforms().register_local(marshaler, make_fake_factory(st), nullptr, MFT_CATEGORY_VIDEO_DECODER,
                                              put_wstr(u"f"), 0, 0, 0, 0, 0),
              S_OK_HR);
    const GuestAddr loc = activate_for(mgr.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !is64).local.at(0));
    EXPECT_EQ(keys_of(loc), (std::vector<MfGuid>{MFT_PROCESS_LOCAL_Attribute, MF_TRANSFORM_FLAGS_Attribute,
                                                 MF_TRANSFORM_CATEGORY_Attribute}));
    (void)release(MfIface::Activate, loc);
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
    // "match local by-clsid probe-a attrs count -> 00000000 4": PROCESS_LOCAL, CLSID, FLAGS, CATEGORY.
    EXPECT_EQ(m2().row("match local by-clsid probe-a attrs count").rest, "4");
    ASSERT_EQ(mgr.transforms().register_local(marshaler, 0, &kProbeA, MFT_CATEGORY_VIDEO_DECODER, put_wstr(u"a"), kMftEnumSync,
                                              0, 0, 0, 0),
              S_OK_HR);
    const GuestAddr byc = activate_for(mgr.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !is64).local.at(0));
    EXPECT_EQ(keys_of(byc), (std::vector<MfGuid>{MFT_PROCESS_LOCAL_Attribute, MFT_TRANSFORM_CLSID_Attribute,
                                                 MF_TRANSFORM_FLAGS_Attribute, MF_TRANSFORM_CATEGORY_Attribute}));
    // "local probe-c (ASYNCMFT) MF_TRANSFORM_FLAGS_Attribute -> 00000000 MFT_ENUM_FLAG_ASYNCMFT": the flags as registered.
    EXPECT_EQ(mft_reported_flags(kMftEnumAsync), kMftEnumAsync);
    EXPECT_EQ(mft_reported_flags(0), kMftEnumSync);  // "local factory-a (Flags=0) ... MFT_ENUM_FLAG_SYNCMFT"
    (void)release(MfIface::Activate, byc);
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
}

TEST_P(MfActivate, ActivateStores) {
    auto r = m2();
    host_h264();
    const auto take = [&] {
        return activate_for(persistent(MFT_CATEGORY_VIDEO_DECODER, CLSID_CMSH264DecoderMFT));
    };
    const MfGuid probe_key = mf_guid(0x7a1c0312, 0x5555, 0x4e4e, 0x9f, 0x9f, 1, 2, 3, 4, 5, 0x01);
    const GuestAddr a = take();
    ASSERT_EQ(hr(MfIface::Activate, a, 21, {put_guid(probe_key), 7}), S_OK_HR);
    // "stores probe key on re-enumerated activate -> c00d36e6 fresh=1": every enumeration builds new activates.
    const GuestAddr b = take();
    EXPECT_NE(a, b);  // "stores two enumerations: other"
    EXPECT_EQ(hr(MfIface::Activate, b, 7, {put_guid(probe_key), alloc(4)}), r.row("stores probe key on re-enumerated activate").hr);
    // "stores ActivateObject -> 00000000 attrs grew=0"
    const usize before = keys_of(b).size();
    auto [h, o] = activate(b);
    EXPECT_EQ(h, r.row("stores ActivateObject").hr);
    EXPECT_EQ(keys_of(b).size(), before);
    EXPECT_EQ(hr(MfIface::Activate, b, 28), r.row("stores LockStore").hr);
    EXPECT_EQ(hr(MfIface::Activate, b, 29), r.row("stores UnlockStore").hr);
    auto [q1, p1] = qi(MfIface::Activate, b, MfObjectTable::iid(MfIface::Attributes));
    EXPECT_EQ(q1, r.row("stores activate QI IID_IMFAttributes").hr);
    auto [q2, p2] = qi(MfIface::Activate, b, IID_IMFActivate);
    EXPECT_EQ(q2, r.row("stores activate QI IID_IMFActivate").hr);
    EXPECT_EQ(qi(MfIface::Activate, b, IID_IMFTransform).first, r.row("stores activate QI IID_IMFTransform").hr);
    drop(o);
    (void)release(MfIface::Activate, p1);
    (void)release(MfIface::Activate, p2);
    (void)release(MfIface::Activate, a);
    (void)release(MfIface::Activate, b);
}

TEST_P(MfActivate, FieldOfUseUnlock) {
    // A registry FIELDOFUSE transform is unlocked (Learn "Field of Use Restrictions").
    MftRegistration fou;
    fou.source = MftSource::Persistent;
    fou.clsid = kProbeA;
    fou.category = MFT_CATEGORY_VIDEO_DECODER;
    fou.name = u"fou";
    fou.flags = kMftEnumSync | kMftEnumFieldOfUse;
    ASSERT_EQ(MfTransformRegistry::write_persistent(*mgr.services().registry, fou, !is64), 0u);
    mgr.transforms().register_host_class(kProbeA, [this](Marshaler& m, const MfGuid&, GuestAddr out) {
        const GuestAddr f = make_fake({IID_IMFTransform});
        made.push_back(f);
        return m.write_ptr(out, f).is_ok() ? S_OK_HR : E_POINTER_HR;
    });
    auto calls = std::make_shared<std::atomic<u32>>(0);
    auto arg = std::make_shared<GuestAddr>(0);
    const GuestAddr unlock = make_unlock(calls, arg, S_OK_HR);
    const GuestAddr act = activate_for(persistent(MFT_CATEGORY_VIDEO_DECODER, kProbeA));
    set_unlock(act, unlock);
    auto [h, o] = activate(act);
    EXPECT_EQ(h, S_OK_HR);
    EXPECT_EQ(calls->load(), 1u);
    ASSERT_EQ(made.size(), 1u);
    EXPECT_EQ(*arg, made[0]);
    drop(o);
    EXPECT_EQ(release(MfIface::Activate, act), 0u);
    EXPECT_EQ(fake_refs(unlock), 1u);
    EXPECT_EQ(fake_refs(made[0]), 0u);

    // A local FIELDOFUSE registration is never unlocked:
    // "fieldofuse fresh unlock ActivateObject -> 00000000 out=set CreateInstance calls=1 Unlock calls=0".
    const Row lr = m2().row("fieldofuse fresh unlock ActivateObject");
    auto st = std::make_shared<FakeFactoryState>();
    st->instance_iids = {IID_IMFTransform};
    ASSERT_EQ(mgr.transforms().register_local(marshaler, make_fake_factory(st), nullptr, MFT_CATEGORY_VIDEO_DECODER,
                                              put_wstr(u"f"), kMftEnumSync | kMftEnumFieldOfUse, 0, 0, 0, 0),
              S_OK_HR);
    calls->store(0);
    const GuestAddr la = activate_for(mgr.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !is64).local.at(0));
    set_unlock(la, unlock);
    auto [lh, lo] = activate(la);
    EXPECT_EQ(lh, lr.hr);
    EXPECT_NE(lr.rest.find("Unlock calls=0"), std::string::npos);
    EXPECT_EQ(calls->load(), 0u);
    drop(lo);
    EXPECT_EQ(release(MfIface::Activate, la), 0u);
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
}

TEST_P(MfActivate, UnlockFailureReleasesObject) {
    MftRegistration fou;
    fou.source = MftSource::Persistent;
    fou.clsid = kProbeA;
    fou.category = MFT_CATEGORY_VIDEO_DECODER;
    fou.name = u"fou";
    fou.flags = kMftEnumSync | kMftEnumFieldOfUse;
    ASSERT_EQ(MfTransformRegistry::write_persistent(*mgr.services().registry, fou, !is64), 0u);
    mgr.transforms().register_host_class(kProbeA, [this](Marshaler& m, const MfGuid&, GuestAddr out) {
        const GuestAddr f = make_fake({IID_IMFTransform});
        made.push_back(f);
        return m.write_ptr(out, f).is_ok() ? S_OK_HR : E_POINTER_HR;
    });
    auto calls = std::make_shared<std::atomic<u32>>(0);
    auto arg = std::make_shared<GuestAddr>(0);
    const GuestAddr unlock = make_unlock(calls, arg, E_FAIL_HR);
    const GuestAddr act = activate_for(persistent(MFT_CATEGORY_VIDEO_DECODER, kProbeA));
    set_unlock(act, unlock);
    auto [h, o] = activate(act);
    EXPECT_EQ(h, E_FAIL_HR);
    EXPECT_EQ(o, 0u);
    ASSERT_EQ(made.size(), 1u);
    EXPECT_EQ(fake_refs(made[0]), 0u);  // the refused object is released
    // Not sticky: a later activation tries again.
    auto [h2, o2] = activate(act);
    EXPECT_EQ(h2, E_FAIL_HR);
    EXPECT_EQ(made.size(), 2u);
    EXPECT_EQ(release(MfIface::Activate, act), 0u);
    EXPECT_EQ(fake_refs(unlock), 1u);
}

TEST_P(MfActivate, CreateFailurePassesThrough) {
    auto r = m2();
    auto st = std::make_shared<FakeFactoryState>();
    st->create_hr = E_OUTOFMEMORY_HR;
    st->writes_null = false;
    ASSERT_EQ(mgr.transforms().register_local(marshaler, make_fake_factory(st), nullptr, MFT_CATEGORY_VIDEO_DECODER,
                                              put_wstr(u"f"), 0, 0, 0, 0, 0),
              S_OK_HR);
    const GuestAddr act = activate_for(mgr.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !is64).local.at(0));
    // "local CreateInstance E_OUTOFMEMORY untouched-out ActivateObject -> 8007000e out=null"
    const Row first = r.row("local CreateInstance E_OUTOFMEMORY untouched-out ActivateObject");
    auto [h1, o1] = activate(act);
    EXPECT_EQ(h1, first.hr);
    EXPECT_EQ(first.rest, "out=null");
    EXPECT_EQ(o1, 0u);
    // "... null-out ActivateObject -> c00d36b2 out=null" and every later activation.
    st->writes_null = true;
    auto [h2, o2] = activate(act);
    EXPECT_EQ(h2, r.row("local CreateInstance E_OUTOFMEMORY null-out ActivateObject").hr);
    st->create_hr = S_OK_HR;
    EXPECT_EQ(activate(act, iid_unk).first, r.row("local ActivateObject(IID_IUnknown)").hr);
    EXPECT_EQ(activate(act).first, r.row("local ActivateObject(IID_IMFTransform) after unsupported").hr);
    EXPECT_EQ(release(MfIface::Activate, act), 0u);
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
    // A NULL ppv still creates the object: "local ActivateObject NULL out -> 80004003 CreateInstance calls=1".
    auto st2 = std::make_shared<FakeFactoryState>();
    ASSERT_EQ(mgr.transforms().register_local(marshaler, make_fake_factory(st2), nullptr, MFT_CATEGORY_VIDEO_DECODER,
                                              put_wstr(u"f"), 0, 0, 0, 0, 0),
              S_OK_HR);
    const GuestAddr a2 = activate_for(mgr.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !is64).local.at(0));
    const Row nul = r.row("local ActivateObject NULL out");
    EXPECT_EQ(hr(MfIface::Activate, a2, 33, {iid_mft, 0}), nul.hr);
    EXPECT_EQ(st2->create_calls.load(), 1u);
    EXPECT_EQ(release(MfIface::Activate, a2), 0u);
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
}

TEST_P(MfActivate, FactoryThatEnumeratesDoesNotDeadlock) {
    auto st = std::make_shared<FakeFactoryState>();
    st->instance_iids = {IID_IMFTransform};
    const GuestAddr name = put_wstr(u"reentrant");
    const MfGuid inner = mf_guid(0x7a1c0500, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1);
    st->on_create = [&](Marshaler& m) {
        (void)mgr.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !m.cpu_is_64bit());
        EXPECT_EQ(mgr.transforms().register_local(m, 0, &inner, MFT_CATEGORY_VIDEO_DECODER, name, 0, 0, 0, 0, 0), S_OK_HR);
    };
    ASSERT_EQ(mgr.transforms().register_local(marshaler, make_fake_factory(st), nullptr, MFT_CATEGORY_VIDEO_DECODER, name,
                                              0, 0, 0, 0, 0),
              S_OK_HR);
    const GuestAddr act = activate_for(mgr.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !is64).local.at(0));
    auto fut = std::async(std::launch::async, [&] {
        cpu::CpuState c;
        init_cpu(c, 30);
        Marshaler tm(memory);
        tm.attach_cpu(c);
        auto obj = mgr.table().find_as<MfActivateObject>(act);
        const GuestAddr out = alloc(8);
        return obj->activate_object(tm, iid_mft, out);
    });
    ASSERT_EQ(fut.wait_for(std::chrono::seconds(5)), std::future_status::ready) << "ActivateObject deadlocked";
    EXPECT_EQ(fut.get(), S_OK_HR);
    EXPECT_EQ(mgr.transforms().local_count(), 2u);
    EXPECT_EQ(release(MfIface::Activate, act), 0u);
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
}

TEST_P(MfActivate, AllGuestRefsBalanced) {
    auto st = std::make_shared<FakeFactoryState>();
    st->instance_iids = {IID_IMFTransform};
    const GuestAddr fa = make_fake_factory(st);
    ASSERT_EQ(mgr.transforms().register_local(marshaler, fa, nullptr, MFT_CATEGORY_VIDEO_DECODER, put_wstr(u"f"), 0, 0, 0,
                                              0, 0),
              S_OK_HR);
    const GuestAddr act = activate_for(mgr.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !is64).local.at(0));
    // "local factory-b refs with only the kept activate: 2" (1 own + 1 activate) after unregistration.
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, fa), S_OK_HR);
    EXPECT_EQ(fake_refs(fa), 2u);
    // "local activate kept across MFTUnregisterLocal ActivateObject -> 00000000 CreateInstance calls=1"
    auto [h, o] = activate(act);
    EXPECT_EQ(h, m2().row("local activate kept across MFTUnregisterLocal ActivateObject").hr);
    EXPECT_EQ(st->create_calls.load(), 1u);
    drop(o);
    EXPECT_EQ(release(MfIface::Activate, act), 0u);
    // "local factory-b refs after the kept activate released: 1"
    EXPECT_EQ(fake_refs(fa), 1u);
    ASSERT_EQ(st->made.size(), 1u);
    EXPECT_EQ(fake_refs(st->made[0]), 0u);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfActivate, PackagedWithoutHostIsClassNotRegistered) {
    const GuestAddr act = activate_for(mgr.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !is64).packaged.at(0));
    auto [h, o] = activate(act);
    EXPECT_EQ(h, 0x80040154u);
    EXPECT_EQ(o, 0u);
    // A COM-class activate without a host class or COM service is the same.
    const GuestAddr h264 = activate_for(persistent(MFT_CATEGORY_VIDEO_DECODER, CLSID_CMSH264DecoderMFT));
    EXPECT_EQ(activate(h264).first, 0x80040154u);
    (void)release(MfIface::Activate, act);
    (void)release(MfIface::Activate, h264);
}

INSTANTIATE_TEST_SUITE_P(Bits, MfActivate, ::testing::Bool(), bits_name);

} // namespace
