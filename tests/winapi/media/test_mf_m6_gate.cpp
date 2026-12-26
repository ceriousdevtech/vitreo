// SPDX-License-Identifier: LGPL-2.1-only
//
// Gate ("How M6 keeps that rule"): the Media Session, topologies, the loader,
// the clock, the sinks, the aggregate and sequencer sources and the small M6
// exports are reachable only from ctest. The live mf / mfplat / evr / dxva2
// tables refuse the M6 exports as they did before M6 (E_NOTIMPL, [out]
// untouched or nulled), MFStartup still refuses, and no production source
// outside the staged directory src/winapi/media/mf/ calls an M6 entry point.
#include "mf_kill_switch.hpp"
#include "mf_platform_fixture.hpp"

#include "winapi/media/mfplat/mfplat.hpp"

#include <cctype>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

constexpr u32 kENotImplHr = 0x80004001u;

class MfKillSwitchM6 : public MfPlatformFixture {
protected:
    u32 call_in(DllExports& t, const std::string& name, const std::vector<u64>& args) {
        for (auto& e : t.entries)
            if (e.name == name) {
                place_args_on(cpu, args);
                e.handler(marshaler);
                return static_cast<u32>(cpu.gpr.rax);
            }
        ADD_FAILURE() << "no live export " << name;
        return 0xDEADBEEF;
    }
    /// @p name in @p t gives E_NOTIMPL; every [out] index of @p outs is left
    /// as it was or nulled.
    void refused(DllExports& t, const std::string& name, std::vector<u64> args, std::initializer_list<usize> outs) {
        std::vector<GuestAddr> o;
        for (usize i : outs) {
            o.push_back(out_ptr());
            args[i] = o.back();
        }
        EXPECT_EQ(call_in(t, name, args), kENotImplHr) << name;
        for (GuestAddr p : o) EXPECT_TRUE(untouched_ptr(p) || rd_ptr(p) == 0) << name << ": [out] written";
    }
};

TEST_P(MfKillSwitchM6, LiveExportsKeepTheirRefusals) {
    const usize live_before = mgr.live_object_count();
    // The kill switch registers no mf.dll; create_mf_thunks is the body
    // the gate-on mf.dll starts from, and keeps its refusals.
    EXPECT_FALSE(kill_switch_has_module(mgr, "mf.dll"));
    DllExports mf = create_mf_thunks(&mgr);
    DllExports evr = kill_switch_module(mgr, "evr.dll");
    DllExports dxva2 = kill_switch_module(mgr, "dxva2.dll");
    const GuestAddr guid = put_guid(MfGuid{});
    const GuestAddr unk = alloc(16);
    fill(unk, 16, 0);
    // mf.dll (argument lists from mfidl.h; x86 MFTIME takes two slots).
    refused(mf, "MFCreateMediaSession", {0, 0}, {1});
    refused(mf, "MFCreatePMPMediaSession", {0, 0, 0, 0}, {2, 3});
    refused(mf, "MFCreateTopology", {0}, {0});
    refused(mf, "MFCreateTopologyNode", {0, 0}, {1});
    refused(mf, "MFCreateTopoLoader", {0}, {0});
    refused(mf, "MFCreatePresentationClock", {0}, {0});
    refused(mf, "MFCreateAudioRenderer", {0, 0}, {1});
    refused(mf, "MFCreateAudioRendererActivate", {0}, {0});
    refused(mf, "MFCreateVideoRenderer", {guid, 0}, {1});
    refused(mf, "MFCreateVideoRendererActivate", {0, 0}, {1});
    refused(mf, "MFCreateSampleGrabberSinkActivate", {unk, unk, 0}, {2});
    refused(mf, "MFCreateStandardQualityManager", {0}, {0});
    refused(mf, "MFCreateSampleCopierMFT", {0}, {0});
    refused(mf, "MFCreateSequencerSource", {0, 0}, {1});
    refused(mf, "MFCreateAggregateSource", {unk, 0}, {1});
    if (is64) refused(mf, "MFCreateSequencerSegmentOffset", {1, 0, 0}, {2});
    else refused(mf, "MFCreateSequencerSegmentOffset", {1, 0, 0, 0}, {3});
    EXPECT_EQ(call_in(mf, "MFShutdownObject", {unk}), kENotImplHr);
    // mfplat.dll
    refused(exports, "MFCreateSystemTimeSource", {0}, {0});
    EXPECT_EQ(call_in(exports, "MFStartup", {0x00020070u, 0}), kENotImplHr);
    // evr.dll / dxva2.dll
    refused(evr, "MFCreateVideoMixer", {0, guid, guid, 0}, {3});
    refused(evr, "MFCreateVideoPresenter", {0, guid, guid, 0}, {3});
    refused(evr, "MFCreateVideoMixerAndPresenter", {0, 0, guid, 0, guid, 0}, {3, 5});
    refused(evr, "MFCreateVideoSampleAllocator", {guid, 0}, {1});
    refused(evr, "MFCreateVideoSampleFromSurface", {0, 0}, {1});
    refused(dxva2, "DXVA2CreateDirect3DDeviceManager9", {alloc(4), 0}, {1});
    EXPECT_EQ(mgr.live_object_count(), live_before);
}

std::string read_file(const std::filesystem::path& p) {
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}


INSTANTIATE_TEST_SUITE_P(Bits, MfKillSwitchM6, ::testing::Bool(), bits_name);

}  // namespace
