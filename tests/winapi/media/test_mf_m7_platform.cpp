// SPDX-License-Identifier: LGPL-2.1-only
//
// The platform flip (MFStartup S_OK through the registered mfplat.dll,
// MFShutdown ending the platform, a second startup) and the built-ins
// enumerable through the capsule registry, with the kill switch removing
// exactly what the gate seeded.
#include "mf_m7_live_fixture.hpp"

#include "winapi/media/mf_inproc_classes.hpp"
#include "winapi/media/mfplat/mf_activate.hpp"
#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mf_transform_registry.hpp"
#include "winapi/media/mfplat/mf_transform_types.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"
#include "winapi/media/media_iids.hpp"

#include <cstring>

#include <set>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

constexpr u32 kMfVersion = 0x20070;               // MF_VERSION (mfapi.h, Windows 7+)
constexpr u32 kBadStartupVersion = 0xC00D36E3u;   // MF_E_BAD_STARTUP_VERSION
constexpr u32 kSyncMft = 0x1, kSortAndFilter = 0x40;
constexpr u32 kAllFlags = 0x3F;                   // MFT_ENUM_FLAG_ALL

class MfM7Platform : public MfM7LiveFixture {
protected:
    struct Enum {
        u32 hr;
        std::vector<GuestAddr> acts;
        GuestAddr array;
    };
    /// MFTEnumEx through the registered mfplat.dll (the category by value:
    /// a pointer on x64, four stack slots on x86).
    Enum enum_ex(const MfGuid& cat, u32 flags, const MfGuid& major, const MfGuid& sub) {
        const GuestAddr in = put_bytes(mft_types_to_blob({{major, sub}}));
        const GuestAddr ppp = out_ptr(), pn = alloc(4);
        fill(pn, 4, 0xCC);
        std::vector<u64> args;
        if (is64) {
            args.push_back(put_guid(cat));
        } else {
            u32 w[4];
            std::memcpy(w, &cat, 16);
            for (u32 v : w) args.push_back(v);
        }
        for (u64 v : {u64{flags}, u64{in}, u64{0}, u64{ppp}, u64{pn}}) args.push_back(v);
        Enum r{call32("mfplat.dll", "MFTEnumEx", args), {}, 0};
        r.array = static_cast<GuestAddr>(rd_ptr(ppp));
        const u32 n = rd32(pn);
        if (r.hr == 0 && r.array != 0)
            for (u32 i = 0; i < n; ++i) r.acts.push_back(static_cast<GuestAddr>(rd_ptr(r.array + i * ptr_size())));
        return r;
    }
    std::optional<MfGuid> clsid_of(GuestAddr act) {
        auto obj = mgr.table().find_as<MfActivateObject>(act);
        if (!obj) return std::nullopt;
        return obj->registration().clsid;
    }
    void free_enum(const Enum& r) {
        for (GuestAddr a : r.acts) (void)release(MfIface::Activate, a);
        if (r.array) mgr.services().task_free(r.array);
    }
    bool listed(const Enum& r, const MfGuid& clsid) {
        for (GuestAddr a : r.acts)
            if (clsid_of(a) == clsid) return true;
        return false;
    }
    MfRegistry& registry() { return *mgr.services().registry; }
};

// Recorded mf_startup_probe: S_OK, MF_E_BAD_STARTUP_VERSION for a major
// above 2; MFShutdown S_OK, also unbalanced.
TEST_P(MfM7Platform, StartupSucceedsAndBalances) {
    load_modules(true);
    EXPECT_EQ(call32("mfplat.dll", "MFStartup", {kMfVersion, 0}), 0u);
    EXPECT_EQ(mgr.startup_count(), 1u);
    EXPECT_EQ(call32("mfplat.dll", "MFStartup", {0x30070, 0}), kBadStartupVersion);
    EXPECT_EQ(call32("mfplat.dll", "MFShutdown", {}), 0u);
    EXPECT_EQ(call32("mfplat.dll", "MFShutdown", {}), 0u);
}

// Review Focus 1 (recorded mf_m7_probe "== M7 movie player": after
// MFShutdown + MFStartup, MFTEnumEx(H.264, SYNC|ASYNC|HARDWARE|SORT) = 1,
// the CMSH264DecoderMFT; mf_m2_registry_probe "local survives
// MFShutdown+MFStartup: factory-a=0").
TEST_P(MfM7Platform, RestartAfterShutdown) {
    load_modules(true);
    ASSERT_EQ(call32("mfplat.dll", "MFStartup", {kMfVersion, 0}), 0u);
    static constexpr MfGuid kLocal = mf_guid(0x7a1c0710, 0x1, 0x2, 1, 2, 3, 4, 5, 6, 7, 8);
    const GuestAddr clsid = put_guid(kLocal);
    const GuestAddr cat = put_guid(mft::MFT_CATEGORY_VIDEO_DECODER);
    const GuestAddr name = put_bytes({'L', 0, 0, 0});
    const GuestAddr in = put_bytes(mft_types_to_blob({{mft::MFMediaType_Video, mft::MFVideoFormat_H264}}));
    // REFCLSID / REFGUID: pointers on both bitnesses (mfapi.h).
    const std::vector<u64> args = {clsid, cat, name, 0, 1, in, 0, 0};
    ASSERT_EQ(call32("mfplat.dll", "MFTRegisterLocalByCLSID", args), 0u);
    {
        Enum r = enum_ex(mft::MFT_CATEGORY_VIDEO_DECODER, kAllFlags, mft::MFMediaType_Video, mft::MFVideoFormat_H264);
        EXPECT_TRUE(listed(r, kLocal));
        free_enum(r);
    }
    ASSERT_EQ(call32("mfplat.dll", "MFShutdown", {}), 0u);
    ASSERT_EQ(call32("mfplat.dll", "MFStartup", {kMfVersion, 0}), 0u);
    Enum r = enum_ex(mft::MFT_CATEGORY_VIDEO_DECODER, 0x1 | 0x2 | 0x4 | kSortAndFilter, mft::MFMediaType_Video,
                     mft::MFVideoFormat_H264);
    EXPECT_EQ(r.hr, 0u);
    EXPECT_FALSE(listed(r, kLocal));
    ASSERT_EQ(r.acts.size(), 1u);
    EXPECT_EQ(clsid_of(r.acts[0]), mft::CLSID_CMSH264DecoderMFT);
    free_enum(r);
    EXPECT_EQ(call32("mfplat.dll", "MFShutdown", {}), 0u);
}

TEST_P(MfM7Platform, StagedContractsOn) {
    mgr.runtime().staged_contracts = false;
    load_modules(true);
    EXPECT_TRUE(mgr.runtime().staged_contracts);
}

TEST_P(MfM7Platform, KillSwitchLeavesTheStagedContractsOff) {
    mgr.runtime().staged_contracts = false;
    load_modules(false);
    EXPECT_FALSE(mgr.runtime().staged_contracts);
    EXPECT_EQ(call32("mfplat.dll", "MFStartup", {kMfVersion, 0}), 0x80004001u);
}

// The catalogue's built-ins, each under its category and input.
TEST_P(MfM7Platform, EnumExListsTheBuiltIns) {
    load_modules(true);
    ASSERT_EQ(call32("mfplat.dll", "MFStartup", {kMfVersion, 0}), 0u);
    struct Want { MfGuid cat, major, sub, clsid; };
    const Want wants[] = {
        {mft::MFT_CATEGORY_VIDEO_DECODER, mft::MFMediaType_Video, mft::MFVideoFormat_H264, mft::CLSID_CMSH264DecoderMFT},
        {mft::MFT_CATEGORY_AUDIO_DECODER, mft::MFMediaType_Audio, mft::MFAudioFormat_AAC, mft::CLSID_MSAACDecMFT},
        {mft::MFT_CATEGORY_AUDIO_DECODER, mft::MFMediaType_Audio, mft::MFAudioFormat_MP3, mft::CLSID_CMP3DecMediaObject},
        {mft::MFT_CATEGORY_AUDIO_DECODER, mft::MFMediaType_Audio, mft::MFAudioFormat_MPEG, mft::CLSID_CMSMPEGAudDecMFT},
        {mft::MFT_CATEGORY_VIDEO_PROCESSOR, mft::MFMediaType_Video, mft::MFVideoFormat_NV12, mft::CLSID_VideoProcessorMFT},
        {mft::MFT_CATEGORY_VIDEO_EFFECT, mft::MFMediaType_Video, mft::MFVideoFormat_NV12, mft::CLSID_CColorConvertDMO},
        {mft::MFT_CATEGORY_AUDIO_EFFECT, mft::MFMediaType_Audio, mft::MFAudioFormat_PCM, mft::CLSID_CResamplerMediaObject},
    };
    for (const auto& w : wants) {
        Enum r = enum_ex(w.cat, kAllFlags, w.major, w.sub);
        EXPECT_EQ(r.hr, 0u);
        EXPECT_TRUE(listed(r, w.clsid)) << std::hex << w.clsid.data1;
        free_enum(r);
    }
    Enum h = enum_ex(mft::MFT_CATEGORY_VIDEO_DECODER, kSyncMft | kSortAndFilter, mft::MFMediaType_Video,
                     mft::MFVideoFormat_H264);
    ASSERT_FALSE(h.acts.empty());
    EXPECT_EQ(clsid_of(h.acts[0]), mft::CLSID_CMSH264DecoderMFT);
    // ActivateObject(IID_IMFTransform) creates the host class.
    const GuestAddr out = out_ptr();
    EXPECT_EQ(hr(MfIface::Activate, h.acts[0], 33, {put_guid(kIID_IMFTransform), out}), 0u);
    const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
    EXPECT_NE(t, 0u);
    EXPECT_EQ(hr(MfIface::Activate, h.acts[0], 34, {}), 0u);  // ShutdownObject
    if (t) (void)mgr.table().release(marshaler, t);
    free_enum(h);
    EXPECT_EQ(call32("mfplat.dll", "MFShutdown", {}), 0u);
}

// A capsule that ran with M7 and then with VITREO_WS8=0
// loses the seeded keys again; an application's own registrations survive.
TEST_P(MfM7Platform, KillSwitchUnseeds) {
    load_modules(true);
    const std::wstring h264_key = std::wstring(kMftTransformsKey) + L"\\" + mft_clsid_key_text(mft::CLSID_CMSH264DecoderMFT);
    const std::wstring h264_class = L"SOFTWARE\\Classes\\CLSID\\" + mf_clsid_key_text(mft::CLSID_CMSH264DecoderMFT) +
                                    L"\\InprocServer32";
    static constexpr MfGuid kApp = mf_guid(0x7a1c0711, 0x1, 0x2, 1, 2, 3, 4, 5, 6, 7, 8);
    const std::wstring app_class = L"SOFTWARE\\Classes\\CLSID\\" + mf_clsid_key_text(kApp) + L"\\InprocServer32";
    for (bool wow32 : {false, true}) {
        EXPECT_TRUE(registry().key_exists(h264_key, wow32));
        auto v = registry().query(h264_class, L"", wow32);
        ASSERT_TRUE(v.has_value());
        EXPECT_EQ(v->reg_type, kRegSz);
        EXPECT_EQ(mf_reg_sz_text(v->data), wow32 ? u"C:\\Windows\\SysWOW64\\msmpeg2vdec.dll" : u"C:\\Windows\\System32\\msmpeg2vdec.dll");
        auto rw = registry().query(L"SOFTWARE\\Classes\\CLSID\\" + mf_clsid_key_text(mfsrc::kClsidMFReadWriteClassFactory) + L"\\InprocServer32", L"", wow32);
        ASSERT_TRUE(rw.has_value());
        EXPECT_EQ(rw->reg_type, kRegExpandSz);
        EXPECT_EQ(mf_reg_sz_text(rw->data), u"%SystemRoot%\\System32\\mfreadwrite.dll");
        EXPECT_EQ(registry().set(app_class, L"", MfRegistry::Value{kRegSz, mf_reg_sz(u"C:\\app\\own.dll")}, wow32), 0u);
    }
    // The application also overwrote the seeded H.264 decoder's ThreadingModel.
    EXPECT_EQ(registry().set(h264_class, L"ThreadingModel", MfRegistry::Value{kRegSz, mf_reg_sz(u"Apartment")}, false), 0u);
    bring_up_media_foundation(mgr, registry(), false);
    for (bool wow32 : {false, true}) {
        EXPECT_FALSE(registry().key_exists(h264_key, wow32));
        EXPECT_FALSE(registry().query(h264_class, L"", wow32).has_value());
        EXPECT_TRUE(registry().query(app_class, L"", wow32).has_value());
    }
    EXPECT_TRUE(registry().query(h264_class, L"ThreadingModel", false).has_value());  // not the seeded data: kept
    EXPECT_FALSE(registry().key_exists(h264_class, true));
}

TEST_P(MfM7Platform, SeedIsIdempotent) {
    load_modules(true);
    auto dump = [&] {
        std::vector<std::pair<std::wstring, std::vector<u8>>> d;
        for (bool wow32 : {false, true})
            for (const auto& c : mf_inproc_classes()) {
                const std::wstring k = L"SOFTWARE\\Classes\\CLSID\\" + mf_clsid_key_text(c.clsid) + L"\\InprocServer32";
                for (const auto& n : registry().value_names(k, wow32)) {
                    auto v = registry().query(k, n, wow32);
                    d.emplace_back(k + L"|" + n, v ? v->data : std::vector<u8>{});
                }
            }
        for (bool wow32 : {false, true})
            for (const auto& s : registry().subkeys(kMftTransformsKey, wow32)) d.emplace_back(s, std::vector<u8>{});
        return d;
    };
    const auto first = dump();
    bring_up_media_foundation(mgr, registry(), true);
    EXPECT_EQ(dump(), first);
    EXPECT_FALSE(first.empty());
}

INSTANTIATE_TEST_SUITE_P(Bitness, MfM7Platform, ::testing::Values(false, true),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

}  // namespace
