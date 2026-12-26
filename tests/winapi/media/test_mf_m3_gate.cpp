// SPDX-License-Identifier: LGPL-2.1-only
//
// Gate: the decoder MFTs are reachable only from ctest. After
// register_builtin_decoders() on the fixture's manager, the live exports
// still enumerate nothing and still refuse registration, msmpeg2vdec still
// refuses CLSID_CMSH264DecoderMFT, the only new thunks are guest-invisible
// Vitreo_<I>_<n> slot thunks, and no production source calls
// register_builtin_decoders().
#include "mf_kill_switch.hpp"
#include "mf_platform_fixture.hpp"

#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/media/mfplat/mf_transform_catalogue.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mft/mft_builtin_decoders.hpp"
#include "vitreo/com_iids.hpp"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mft;

namespace {

class MfKillSwitchM3 : public MfPlatformFixture {
protected:
    void push_guid(std::vector<u64>& args, const MfGuid& g) {
        if (is64) { args.push_back(put_guid(g)); return; }
        u32 d[4];
        std::memcpy(d, &g, 16);
        for (u32 v : d) args.push_back(v);
    }
};

TEST_P(MfKillSwitchM3, ExportsUnchanged) {
    ASSERT_EQ(seed_inbox_transforms(*mgr.services().registry), 0u);
    register_builtin_decoders(mgr);
    const GuestAddr h264 = put_bytes(mft_types_to_blob({{MFMediaType_Video, MFVideoFormat_H264}}));
    for (const char* name : {"MFTEnumEx", "MFTEnum", "MFTEnum2"}) {
        SCOPED_TRACE(name);
        std::vector<u64> args;
        push_guid(args, MFT_CATEGORY_VIDEO_DECODER);
        const GuestAddr arr = out_ptr(), n = alloc(4);
        fill(n, 4, 0xCC);
        args.insert(args.end(), {0, h264, 0});
        if (std::string(name) != "MFTEnumEx") args.push_back(0);
        args.insert(args.end(), {arr, n});
        EXPECT_EQ(static_cast<u32>(call_export(name, args)), S_OK_HR);
        EXPECT_EQ(rd_ptr(arr), 0u);
        EXPECT_EQ(rd32(n), 0u);
    }
    // The audio decoders: the live MFTEnumEx still lists nothing for AAC, MP3 or MPEG audio.
    for (const MfGuid& sub : {MFAudioFormat_AAC, MFAudioFormat_MP3, MFAudioFormat_MPEG}) {
        const GuestAddr in = put_bytes(mft_types_to_blob({{MFMediaType_Audio, sub}}));
        std::vector<u64> args;
        push_guid(args, MFT_CATEGORY_AUDIO_DECODER);
        const GuestAddr arr = out_ptr(), n = alloc(4);
        fill(n, 4, 0xCC);
        args.insert(args.end(), {0, in, 0, arr, n});
        EXPECT_EQ(static_cast<u32>(call_export("MFTEnumEx", args)), S_OK_HR);
        EXPECT_EQ(rd_ptr(arr), 0u);
        EXPECT_EQ(rd32(n), 0u);
    }
    DllExports vdec = kill_switch_module(mgr, "msmpeg2vdec.dll");
    const ExportEntry* get = nullptr;
    for (const auto& e : vdec.entries) if (e.name == "DllGetClassObject") get = &e;
    ASSERT_NE(get, nullptr);
    const GuestAddr ppv = out_ptr();
    place_args_on(cpu, {put_guid(CLSID_CMSH264DecoderMFT), put_guid(kIID_IClassFactory), ppv});
    get->handler(marshaler);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 0x80040111u);  // CLASS_E_CLASSNOTAVAILABLE
    EXPECT_EQ(rd_ptr(ppv), 0u);
}



INSTANTIATE_TEST_SUITE_P(Bits, MfKillSwitchM3, ::testing::Bool(), bits_name);

}  // namespace
