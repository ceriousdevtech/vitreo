// SPDX-License-Identifier: LGPL-2.1-only
//
// Gate ("How M5 keeps that rule"): the sources, the resolver, the converters
// and the Source Reader are reachable only from ctest. The live mfplat / mf /
// mfreadwrite tables refuse the M5 exports as they did before M5 ([out]
// nulled), MFTEnumEx finds no converter, and no production source calls the
// staged entry points.
#include "mf_kill_switch.hpp"
#include "mf_platform_fixture.hpp"

#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mfplat.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

constexpr u32 kENotImplHr = 0x80004001u;

class MfKillSwitchM5 : public MfPlatformFixture {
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
};

TEST_P(MfKillSwitchM5, LiveExportsKeepTheirRefusals) {
    const usize live_before = mgr.live_object_count();
    DllExports rw = kill_switch_module(mgr, "mfreadwrite.dll");
    const auto refused = [&](DllExports& t, const std::string& name, std::vector<u64> args, usize out_index) {
        const GuestAddr out = out_ptr();
        args[out_index] = out;
        EXPECT_EQ(call_in(t, name, args), kENotImplHr) << name;
        EXPECT_EQ(rd_ptr(out), 0u) << name << ": [out] not nulled";
    };
    const GuestAddr url = alloc(64);
    fill(url, 64, 0);
    {
        // The table refusal of an HRESULT export (mf_export_table.inc):
        // E_NOTIMPL, nothing written.
        const GuestAddr out = out_ptr();
        EXPECT_EQ(call_in(exports, "MFCreateSourceResolver", {out}), kENotImplHr);
        EXPECT_TRUE(untouched_ptr(out));
    }
    refused(rw, "MFCreateSourceReaderFromURL", {url, 0, 0}, 2);
    refused(rw, "MFCreateSourceReaderFromByteStream", {alloc(16), 0, 0}, 2);
    refused(rw, "MFCreateSourceReaderFromMediaSource", {alloc(16), 0, 0}, 2);
    for (const char* name : {"MFRegisterLocalSchemeHandler", "MFRegisterLocalByteStreamHandler", "MFGetSupportedSchemes",
                             "MFGetSupportedMimeTypes"}) {
        bool found = false;
        for (auto& e : exports.entries) found = found || e.name == name;
        EXPECT_TRUE(found) << name << " is in the live mfplat table";
        const GuestAddr pv = alloc(24, 8);
        fill(pv, 24, 0xCC);
        const u32 h = call_in(exports, name, {url, url, alloc(16)});
        EXPECT_TRUE(h & 0x80000000u) << name << " -> " << std::hex << h;
        (void)pv;
    }
    // MFTEnumEx finds no converter (the converters are not registered
    // while the gate is off: register_builtin_converters has no production caller).
    for (const MfGuid& cat : {mft::MFT_CATEGORY_VIDEO_PROCESSOR, mft::MFT_CATEGORY_VIDEO_EFFECT, mft::MFT_CATEGORY_AUDIO_EFFECT}) {
        const GuestAddr ppp = out_ptr(), pn = alloc(4);
        fill(pn, 4, 0xCC);
        std::vector<u64> args;
        // MFTEnumEx(GUID guidCategory (by value), UINT32 Flags, in, out, pppMFTActivate, pnumMFTActivate)
        if (is64) {
            args = {put_guid(cat), 0x40 | 0x10 | 0x1, 0, 0, ppp, pn};
        } else {
            u32 w[4];
            std::memcpy(w, &cat, 16);
            args = {w[0], w[1], w[2], w[3], 0x40 | 0x10 | 0x1, 0, 0, ppp, pn};
        }
        (void)call_in(exports, "MFTEnumEx", args);
        EXPECT_EQ(rd32(pn), 0u);
    }
    EXPECT_EQ(mgr.live_object_count(), live_before);
}

std::string read_file(const std::filesystem::path& p) {
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}


INSTANTIATE_TEST_SUITE_P(Bits, MfKillSwitchM5, ::testing::Bool(), bits_name);

}  // namespace
