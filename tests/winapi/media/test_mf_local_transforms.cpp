// Process-local transform registrations: MFTRegisterLocal,
// MFTRegisterLocalByCLSID, MFTUnregisterLocal, MFTUnregisterLocalByCLSID.
// Learn MFTRegisterLocal*, mfapi.h (NULL unregisters all), and
// mf_m2_registry_probe "== Local registration" / "== Deferred faulting calls"
// rows for every case Learn leaves open.
#include "mf_oracle_replay.hpp"
#include "mf_platform_fixture.hpp"

#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mf_transform_registry.hpp"

#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mft;

namespace {

constexpr MfGuid kProbeA = mf_guid(0x7a1c0310, 0x5555, 0x4e4e, 0x9f, 0x9f, 1, 2, 3, 4, 5, 0x0a);

class MfLocalTransforms : public MfPlatformFixture {
protected:
    void SetUp() override {
        MfPlatformFixture::SetUp();
        h264 = put_bytes(mft_types_to_blob({{MFMediaType_Video, MFVideoFormat_H264}}));
        nv12 = put_bytes(mft_types_to_blob({{MFMediaType_Video, MFVideoFormat_NV12}}));
        name = put_wstr(u"vitreo probe factory a");
    }
    u32 reg_factory(GuestAddr f, u32 flags = 0, const MfGuid& cat = MFT_CATEGORY_VIDEO_DECODER) {
        return mgr.transforms().register_local(marshaler, f, nullptr, cat, name, flags, 1, h264, 1, nv12);
    }
    u32 reg_clsid(const MfGuid& clsid, u32 flags = 0) {
        return mgr.transforms().register_local(marshaler, 0, &clsid, MFT_CATEGORY_VIDEO_DECODER, name, flags, 1, h264,
                                               1, nv12);
    }
    std::vector<MftRegistration> locals(const MfGuid& cat = MFT_CATEGORY_VIDEO_DECODER) {
        return mgr.transforms().snapshot(cat, !is64).local;
    }
    Recording rec() const { return Recording::load("mf_m2_registry_probe", is64 ? 64 : 32); }
    GuestAddr h264{0}, nv12{0}, name{0};
};

TEST_P(MfLocalTransforms, RegisterAndSnapshotOrder) {
    auto st = std::make_shared<FakeFactoryState>();
    const GuestAddr fa = make_fake_factory(st), fb = make_fake_factory(st);
    ASSERT_EQ(reg_factory(fa), S_OK_HR);
    ASSERT_EQ(reg_factory(fb, kMftEnumSync), S_OK_HR);
    ASSERT_EQ(reg_clsid(kProbeA), S_OK_HR);
    auto l = locals();
    ASSERT_EQ(l.size(), 3u);
    EXPECT_EQ(l[0].class_factory, fa);
    EXPECT_EQ(l[1].class_factory, fb);
    EXPECT_EQ(l[2].clsid, kProbeA);
    EXPECT_LT(l[0].order, l[1].order);
    EXPECT_LT(l[1].order, l[2].order);
    EXPECT_FALSE(l[0].clsid.has_value());
    EXPECT_EQ(l[0].name, u"vitreo probe factory a");
    EXPECT_EQ(l[0].inputs.size(), 1u);
    EXPECT_EQ(l[0].flags, 0u);  // kept as given; reported as SYNCMFT by the activate
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
}

TEST_P(MfLocalTransforms, FactoryRefBalancedOverRegisterUnregister) {
    auto st = std::make_shared<FakeFactoryState>();
    const GuestAddr fa = make_fake_factory(st);
    const u32 r0 = fake_refs(fa);
    // "MFTRegisterLocal(factory-a, Flags=0) -> 00000000 refs+1"
    ASSERT_EQ(reg_factory(fa), S_OK_HR);
    EXPECT_NE(rec().fact("MFTRegisterLocal(factory-a, Flags=0) -> ").find("refs+1"), std::string::npos);
    EXPECT_EQ(fake_refs(fa), r0 + 1);
    // "MFTRegisterLocal(factory-a) twice -> 00000000 entries 1 -> 1"
    ASSERT_EQ(reg_factory(fa), rec().row("MFTRegisterLocal(factory-a) twice").hr);
    EXPECT_EQ(locals().size(), 1u);
    // "MFTUnregisterLocal(factory-a) -> 00000000 refs-2 entries=0"
    const Row un = rec().row("MFTUnregisterLocal(factory-a)");
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, fa), un.hr);
    EXPECT_NE(un.rest.find("refs-2 entries=0"), std::string::npos);
    EXPECT_EQ(fake_refs(fa), r0);
    EXPECT_TRUE(locals().empty());
    // "MFTUnregisterLocal(factory-a) again -> 80070490 refs-0 entries=0"
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, fa), rec().row("MFTUnregisterLocal(factory-a) again").hr);
    EXPECT_EQ(fake_refs(fa), r0);
    EXPECT_EQ(st->create_calls.load(), 0u);  // "CreateInstance calls at registration=0"
    EXPECT_EQ(st->lock_calls.load(), 0u);    // "LockServer calls=0"
}

TEST_P(MfLocalTransforms, ArgumentFailuresMatchRecording) {
    auto r = rec();
    auto st = std::make_shared<FakeFactoryState>();
    const GuestAddr fa = make_fake_factory(st);
    EXPECT_EQ(mgr.transforms().register_local(marshaler, fa, nullptr, MFT_CATEGORY_VIDEO_DECODER, 0, 0, 1, h264, 1, nv12),
              r.row("MFTRegisterLocal NULL name").hr);
    EXPECT_TRUE(locals().empty());
    EXPECT_EQ(reg_clsid(MfGuid{}), r.row("MFTRegisterLocalByCLSID(GUID_NULL)").hr);
    EXPECT_EQ(mgr.transforms().register_local(marshaler, 0, nullptr, MFT_CATEGORY_VIDEO_DECODER, name, 0, 1, h264, 1, nv12),
              r.row("MFTRegisterLocal(NULL factory)").hr);
    EXPECT_TRUE(locals().empty());
    EXPECT_EQ(mgr.transforms().register_local(marshaler, fa, nullptr, MFT_CATEGORY_VIDEO_DECODER, name, 0, 1, 0, 1, nv12),
              r.row("MFTRegisterLocal cInputTypes=1 NULL array").hr);
    EXPECT_EQ(mgr.transforms().register_local(marshaler, fa, nullptr, MFT_CATEGORY_VIDEO_DECODER, name, 0, 1, h264, 1, 0),
              r.row("MFTRegisterLocal cOutputTypes=1 NULL array").hr);
    ASSERT_EQ(locals().size(), 1u);
    EXPECT_TRUE(locals()[0].outputs.empty());
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, fa), S_OK_HR);
    // "MFTRegisterLocal GUID_NULL category -> 00000000", found only by a GUID_NULL enumeration.
    EXPECT_EQ(reg_factory(fa, 0, MfGuid{}), r.row("MFTRegisterLocal GUID_NULL category").hr);
    EXPECT_TRUE(locals(MFT_CATEGORY_VIDEO_DECODER).empty());
    EXPECT_EQ(locals(MfGuid{}).size(), 1u);
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
    EXPECT_EQ(fake_refs(fa), 1u);
}

TEST_P(MfLocalTransforms, UnregisterAllWithNull) {
    auto r = rec();
    auto st = std::make_shared<FakeFactoryState>();
    const GuestAddr fa = make_fake_factory(st), fb = make_fake_factory(st);
    ASSERT_EQ(reg_factory(fa), S_OK_HR);
    ASSERT_EQ(reg_factory(fb), S_OK_HR);
    ASSERT_EQ(reg_clsid(kProbeA), S_OK_HR);
    // "MFTUnregisterLocal(NULL) with two factories and one clsid -> 00000000 factory-a=0 factory-b=0 probe-a=0 refs a=1 b=1"
    const Row all = r.row("MFTUnregisterLocal(NULL) with two factories and one clsid");
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), all.hr);
    EXPECT_TRUE(locals().empty());
    EXPECT_EQ(static_cast<long long>(fake_refs(fa)), field(all.rest, "a").value_or(-1));
    EXPECT_EQ(static_cast<long long>(fake_refs(fb)), field(all.rest, "b").value_or(-1));
    EXPECT_EQ(mgr.transforms().unregister_local_by_clsid(marshaler, kProbeA),
              r.row("MFTUnregisterLocalByCLSID(probe-a) after NULL").hr);
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), r.row("MFTUnregisterLocal(NULL) with none").hr);
}

TEST_P(MfLocalTransforms, UnregisterByClsidUnknownIsNotFound) {
    auto r = rec();
    EXPECT_EQ(mgr.transforms().unregister_local_by_clsid(marshaler, kProbeA), 0x80070490u);
    ASSERT_EQ(reg_clsid(kProbeA), S_OK_HR);
    EXPECT_EQ(mgr.transforms().unregister_local_by_clsid(marshaler, kProbeA), r.row("MFTUnregisterLocalByCLSID(probe-a)").hr);
    // mf_video_mft_probe: "MFTUnregisterLocalByCLSID twice -> 80070490"
    EXPECT_EQ(mgr.transforms().unregister_local_by_clsid(marshaler, kProbeA),
              Recording::load("mf_video_mft_probe", is64 ? 64 : 32).row("MFTUnregisterLocalByCLSID twice").hr);
    // "MFTUnregisterLocalByCLSID(GUID_NULL) with a factory registration -> 80070057 factory-a=1"
    auto st = std::make_shared<FakeFactoryState>();
    const GuestAddr fa = make_fake_factory(st);
    ASSERT_EQ(reg_factory(fa), S_OK_HR);
    const Row g = r.row("MFTUnregisterLocalByCLSID(GUID_NULL) with a factory registration");
    EXPECT_EQ(mgr.transforms().unregister_local_by_clsid(marshaler, MfGuid{}), g.hr);
    EXPECT_EQ(locals().size(), 1u);
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
}

TEST_P(MfLocalTransforms, LocalsEndAtLastShutdown) {
    // "local survives MFShutdown+MFStartup: factory-a=0 probe-a=0": the
    // platform's last MFShutdown ends every local registration.
    EXPECT_EQ(rec().fact("local survives MFShutdown+MFStartup: "), "factory-a=0 probe-a=0");
    auto st = std::make_shared<FakeFactoryState>();
    const GuestAddr fa = make_fake_factory(st);
    ASSERT_EQ(mgr.startup(0x00020070u), S_OK_HR);
    ASSERT_EQ(mgr.startup(0x00020070u), S_OK_HR);
    ASSERT_EQ(reg_factory(fa), S_OK_HR);
    ASSERT_EQ(reg_clsid(kProbeA), S_OK_HR);
    EXPECT_EQ(mgr.shutdown(marshaler), S_OK_HR);  // one startup reference left
    EXPECT_EQ(locals().size(), 2u);
    EXPECT_EQ(mgr.shutdown(marshaler), rec().row("local MFShutdown").hr);
    EXPECT_TRUE(locals().empty());
    EXPECT_EQ(fake_refs(fa), 1u);
    // An MFShutdown with no startup reference left changes nothing.
    ASSERT_EQ(reg_clsid(kProbeA), S_OK_HR);
    EXPECT_EQ(mgr.shutdown(marshaler), S_OK_HR);
    EXPECT_EQ(locals().size(), 1u);
}

TEST_P(MfLocalTransforms, ConcurrentRegisterAndSnapshot) {
    constexpr int kIters = 200;
    std::atomic<bool> stop{false};
    auto worker = [&](u32 slot, u32 tag) {
        cpu::CpuState c;
        init_cpu(c, slot);
        Marshaler tm(memory);
        tm.attach_cpu(c);
        for (int i = 0; i < kIters; ++i) {
            const MfGuid clsid = mf_guid(0x7a1c0400u + tag, 0, 0, 0, 0, 0, 0, 0, 0, static_cast<u8>(i >> 8),
                                         static_cast<u8>(i));
            EXPECT_EQ(mgr.transforms().register_local(tm, 0, &clsid, MFT_CATEGORY_VIDEO_DECODER, name, 0, 1, h264, 1,
                                                      nv12),
                      S_OK_HR);
        }
    };
    std::thread reader([&] {
        while (!stop.load()) (void)mgr.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !is64);
    });
    std::thread a(worker, 20u, 1u), b(worker, 21u, 2u);
    a.join();
    b.join();
    stop = true;
    reader.join();
    EXPECT_EQ(locals().size(), static_cast<usize>(2 * kIters));
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
}

INSTANTIATE_TEST_SUITE_P(Bits, MfLocalTransforms, ::testing::Bool(), bits_name);

} // namespace
