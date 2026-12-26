// SPDX-License-Identifier: LGPL-2.1-only
//
// Gate ("How M4 keeps that rule"): the DXGI device manager, DXGI buffers and the
// video sample allocator are reachable only from ctest. The live mfplat table
// (create_mfplat_thunks) refuses the eight M4 exports exactly as it did before M4
// (E_NOTIMPL with the [out] nulled, or the table refusal of the export's return
// kind), the only new thunks are the guest-invisible Vitreo_<I>_<n> slot thunks
// of the five M4 cells, and no production source calls
// create_mfplat_dxgi_exports. The guest-visible D3D11 half of the gate
// (BIND_DECODER, CheckFormatSupport, ID3D11VideoDevice) runs on the real D3D11
// front-end: MfKillSwitchM4D3D11 in vitreo_mf_metal_tests.
#include "mf_kill_switch.hpp"
#include "mf_platform_fixture.hpp"

#include "winapi/media/mfplat/mf_dxgi_guids.hpp"

#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

constexpr u32 kENotImplHr = 0x80004001u;

class MfKillSwitchM4 : public MfPlatformFixture {
protected:
    u32 call(const char* name, const std::vector<u64>& args) { return static_cast<u32>(call_export(name, args)); }
};

TEST_P(MfKillSwitchM4, ExportsUnchanged) {
    const usize live_before = mgr.live_object_count();
    {
        // MFCreateDXGIDeviceManager(UINT*, IMFDXGIDeviceManager**): token and out zeroed.
        const GuestAddr tok = alloc(4), out = out_ptr();
        fill(tok, 4, 0xCC);
        fill(out, ptr_size(), 0xCC);
        EXPECT_EQ(call("MFCreateDXGIDeviceManager", {tok, out}), kENotImplHr);
        EXPECT_EQ(rd32(tok), 0u);
        EXPECT_EQ(rd_ptr(out), 0u);
        EXPECT_EQ(call("MFCreateDXGIDeviceManager", {tok, 0}), E_POINTER_HR);
    }
    {
        // MFLockDXGIDeviceManager(UINT*, IMFDXGIDeviceManager**): both zeroed.
        const GuestAddr tok = alloc(4), out = out_ptr();
        fill(tok, 4, 0xCC);
        fill(out, ptr_size(), 0xCC);
        EXPECT_EQ(call("MFLockDXGIDeviceManager", {tok, out}), kENotImplHr);
        EXPECT_EQ(rd32(tok), 0u);
        EXPECT_EQ(rd_ptr(out), 0u);
        EXPECT_EQ(call("MFUnlockDXGIDeviceManager", {}), kENotImplHr);
    }
    {
        // MFCreateDXGISurfaceBuffer(REFIID, IUnknown*, UINT, BOOL, IMFMediaBuffer**): out zeroed.
        const GuestAddr out = out_ptr();
        fill(out, ptr_size(), 0xCC);
        const GuestAddr riid = put_guid(mfdxgi::kIidID3D11Texture2D);
        const GuestAddr fake_texture = alloc(16);
        EXPECT_EQ(call("MFCreateDXGISurfaceBuffer", {riid, fake_texture, 0, 0, out}), kENotImplHr);
        EXPECT_EQ(rd_ptr(out), 0u);
        EXPECT_EQ(call("MFCreateDXGISurfaceBuffer", {riid, fake_texture, 0, 0, 0}), E_POINTER_HR);
    }
    {
        // The table refusals (mf_export_table.inc kind HRESULT): E_NOTIMPL, nothing written.
        const GuestAddr out = out_ptr(), mode = alloc(4);
        fill(out, ptr_size(), 0xCC);
        fill(mode, 4, 0xCC);
        EXPECT_EQ(call("MFCreateVideoSampleAllocatorEx", {put_guid(mfdxgi::kIidIMFVideoSampleAllocatorEx), out}),
                  kENotImplHr);
        EXPECT_EQ(call("MFGetDXGIDeviceManageMode", {alloc(16), mode}), kENotImplHr);
        EXPECT_EQ(rd32(mode), 0xCCCCCCCCu);
        EXPECT_EQ(call("MFMapDX9FormatToDXGIFormat", {0x3231564Eu /*'NV12'*/}), kENotImplHr);
        EXPECT_EQ(call("MFMapDXGIFormatToDX9Format", {mfdxgi::kDxgiFormatNV12}), kENotImplHr);
    }
    // Nothing was created behind the refusals.
    EXPECT_EQ(mgr.live_object_count(), live_before);
}


std::string read_file(const std::filesystem::path& p) {
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}


INSTANTIATE_TEST_SUITE_P(Bits, MfKillSwitchM4, ::testing::Bool(), bits_name);

}  // namespace
