// Gate: nothing the transform registry builds is guest-visible while the gate is off. The registered MFTEnum
// / MFTEnumEx / MFTEnum2 still return the empty list even with registrations
// present host-side, every other M2 export keeps its table refusal, nothing
// writes the capsule registry, msmpeg2vdec still serves no class, and the
// only new export names are guest-invisible Vitreo_<I>_<n> slot thunks.
#include "mf_kill_switch.hpp"
#include "mf_platform_fixture.hpp"

#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/media/mfplat/mf_transform_catalogue.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mf_transform_registry.hpp"
#include "vitreo/com_iids.hpp"

#include <cstring>
#include <set>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mft;

namespace {

class MfKillSwitchM2 : public MfPlatformFixture {
protected:
    void push_guid(std::vector<u64>& args, const MfGuid& g) {
        if (is64) { args.push_back(put_guid(g)); return; }
        u32 d[4];
        std::memcpy(d, &g, 16);
        for (u32 v : d) args.push_back(v);
    }
};

TEST_P(MfKillSwitchM2, EnumerationStillEmpty) {
    ASSERT_EQ(seed_inbox_transforms(*mgr.services().registry), 0u);
    const MfGuid probe = mf_guid(0x7a1c0310, 0x5555, 0x4e4e, 0x9f, 0x9f, 1, 2, 3, 4, 5, 0x0a);
    ASSERT_EQ(mgr.transforms().register_local(marshaler, 0, &probe, MFT_CATEGORY_VIDEO_DECODER, put_wstr(u"p"), 0, 0, 0, 0,
                                              0),
              S_OK_HR);
    const GuestAddr h264 = put_bytes(mft_types_to_blob({{MFMediaType_Video, MFVideoFormat_H264}}));
    for (const char* name : {"MFTEnumEx", "MFTEnum", "MFTEnum2"}) {
        SCOPED_TRACE(name);
        std::vector<u64> args;
        push_guid(args, MFT_CATEGORY_VIDEO_DECODER);
        const GuestAddr arr = out_ptr(), n = alloc(4);
        fill(n, 4, 0xCC);
        args.insert(args.end(), {0, h264, 0});
        if (std::string(name) != "MFTEnumEx") args.push_back(0);  // pAttributes
        args.insert(args.end(), {arr, n});
        EXPECT_EQ(static_cast<u32>(call_export(name, args)), S_OK_HR);
        EXPECT_EQ(rd_ptr(arr), 0u);
        EXPECT_EQ(rd32(n), 0u);
    }
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
}

TEST_P(MfKillSwitchM2, RegistrationExportsStillRefuse) {
    for (const char* name : {"MFTRegister", "MFTUnregister", "MFTRegisterLocal", "MFTRegisterLocalByCLSID",
                             "MFTUnregisterLocal", "MFTUnregisterLocalByCLSID", "MFTGetInfo",
                             "MFCreateTransformActivate", "MFGetPluginControl", "MFGetMFTMerit"}) {
        SCOPED_TRACE(name);
        ASSERT_NE(index.find(name), index.end()) << name << " is not registered at all";
        // Sentinel-filled blocks in every slot: an [out] write is observable.
        std::vector<u64> args;
        std::vector<GuestAddr> outs;
        for (int i = 0; i < 16; ++i) {
            const GuestAddr p = alloc(64);
            fill(p, 64, 0xCC);
            outs.push_back(p);
            args.push_back(p);
        }
        clear_pending();
        EXPECT_EQ(static_cast<u32>(call_export(name, args)), E_NOTIMPL_HR);
        // No [out] received an object, and nothing was created or registered.
        for (GuestAddr p : outs) {
            const u64 v = rd_ptr(p);
            EXPECT_TRUE(v == 0 || untouched_ptr(p)) << std::hex << v;
        }
        EXPECT_EQ(mgr.live_object_count(), baseline_objects);
        EXPECT_EQ(mgr.transforms().local_count(), 0u);
    }
    EXPECT_FALSE(mgr.services().registry->key_exists(kMftTransformsKey, false));
    EXPECT_FALSE(mgr.services().registry->key_exists(kMftTransformsKey, true));
}

TEST_P(MfKillSwitchM2, NoRegistryWrites) {
    // A manager with production-shaped services (registry, CoCreateInstance)
    // writes nothing on creation or through its registered exports.
    capsule::Registry fresh;
    MfPlatManager other;
    MfPlatServices s = make_services();
    s.registry = std::make_shared<CapsuleMfRegistry>(fresh);
    s.co_create_instance = [](Marshaler&, const MfGuid&, const MfGuid&, GuestAddr) { return 0x80040154u; };
    other.set_services(std::move(s));
    DllExports ex = kill_switch_module(other, "mfplat.dll");
    CapsuleMfRegistry view(fresh);
    for (bool wow32 : {false, true}) {
        EXPECT_FALSE(view.key_exists(L"SOFTWARE\\Classes\\MediaFoundation", wow32));
        EXPECT_FALSE(view.key_exists(kMftHardwareKey, wow32));
    }
    // The packaged HEVC registration is process state only.
    EXPECT_EQ(other.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !is64).packaged.size(), 1u);
    EXPECT_TRUE(other.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !is64).persistent.empty());
}

TEST_P(MfKillSwitchM2, Msmpeg2vdecStillRefuses) {
    DllExports vdec = kill_switch_module(mgr, "msmpeg2vdec.dll");
    const ExportEntry* get = nullptr;
    for (const auto& e : vdec.entries) if (e.name == "DllGetClassObject") get = &e;
    ASSERT_NE(get, nullptr);
    const GuestAddr ppv = out_ptr();
    place_args_on(cpu, {put_guid(CLSID_CMSH264DecoderMFT), put_guid(kIID_IClassFactory),
                        ppv});
    get->handler(marshaler);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 0x80040111u);  // CLASS_E_CLASSNOTAVAILABLE
    EXPECT_EQ(rd_ptr(ppv), 0u);
}


INSTANTIATE_TEST_SUITE_P(Bits, MfKillSwitchM2, ::testing::Bool(), bits_name);

} // namespace
