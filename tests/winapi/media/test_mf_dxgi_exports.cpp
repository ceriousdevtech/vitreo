// SPDX-License-Identifier: LGPL-2.1-only
//
// The staged export table create_mfplat_dxgi_exports() is exactly the eight
// M4 exports, each with the import library's x86 stdcall byte count
// (mf_export_table.inc, generated from mfplat.lib), and each one reached
// through its handler with guest-ABI arguments gives the component's result
// on both bitnesses.
#include "fake_d3d11_bridge.hpp"

#include "winapi/media/mfplat/mf_dxgi_exports.hpp"
#include "winapi/media/mfplat/mf_dxgi_manager.hpp"

#include <set>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mfdxgi;

namespace {

struct TableEntry {
    const char* dll;
    const char* name;
    u16 bytes;
};
#define HRESULT 0
#define BOOL 0
#define PTR 0
#define VOID 0
#define I64 0
#define MF_EXPORT(dll, name, bytes, kind) TableEntry{dll, name, bytes},
const TableEntry kTable[] = {
#include "winapi/media/mfplat/mf_export_table.inc"
};
#undef MF_EXPORT
#undef HRESULT
#undef BOOL
#undef PTR
#undef VOID
#undef I64

class MfDxgiExports : public MfPlatformFixture {
protected:
    void SetUp() override {
        MfPlatformFixture::SetUp();
        mgr.runtime().staged_contracts = true;
        bridge = std::make_shared<FakeD3D11Bridge>(*this);
        mgr.services().d3d11 = bridge;
        dx = create_mfplat_dxgi_exports(mgr);
        for (usize i = 0; i < dx.entries.size(); ++i) dx_index[dx.entries[i].name] = i;
    }
    void TearDown() override {
        mgr.dxgi().shutdown(marshaler);
        MfPlatformFixture::TearDown();
    }
    u32 call_dx(const std::string& name, const std::vector<u64>& args) {
        auto it = dx_index.find(name);
        EXPECT_NE(it, dx_index.end()) << name;
        if (it == dx_index.end()) return 0xDEADBEEF;
        place_args_on(cpu, args);
        dx.entries[it->second].handler(marshaler);
        return static_cast<u32>(cpu.gpr.rax);
    }
    std::shared_ptr<FakeD3D11Bridge> bridge;
    DllExports dx;
    std::map<std::string, usize> dx_index;
};

INSTANTIATE_TEST_SUITE_P(Bitness, MfDxgiExports, ::testing::Values(true, false), bits_name);

TEST_P(MfDxgiExports, StdcallBytesMatchImportLibrary) {
    std::map<std::string, u16> lib;
    for (const auto& e : kTable)
        if (std::string(e.dll) == "mfplat.dll") lib[e.name] = e.bytes;
    const std::set<std::string> m4 = {"MFCreateDXGIDeviceManager", "MFLockDXGIDeviceManager", "MFUnlockDXGIDeviceManager",
                                      "MFGetDXGIDeviceManageMode", "MFCreateDXGISurfaceBuffer", "MFMapDX9FormatToDXGIFormat",
                                      "MFMapDXGIFormatToDX9Format", "MFCreateVideoSampleAllocatorEx"};
    std::set<std::string> seen;
    for (const auto& e : dx.entries) {
        EXPECT_TRUE(seen.insert(e.name).second) << "duplicate " << e.name;
        auto it = lib.find(e.name);
        ASSERT_NE(it, lib.end()) << e.name << " is not an mfplat.dll export";
        EXPECT_EQ(e.stdcall_bytes, it->second) << e.name;
        EXPECT_FALSE(e.internal) << e.name;
        EXPECT_TRUE(static_cast<bool>(e.handler)) << e.name;
    }
    EXPECT_EQ(seen, m4);
}

TEST_P(MfDxgiExports, EveryExportThroughItsThunk) {
    // MFCreateDXGIDeviceManager: a nonzero token and a manager cell.
    const GuestAddr tok = alloc(8), out = alloc(8);
    fill(tok, 8, 0xCC);
    fill(out, 8, 0xCC);
    ASSERT_EQ(call_dx("MFCreateDXGIDeviceManager", {tok, out}), S_OK_HR);
    EXPECT_NE(rd32(tok), 0u);
    EXPECT_EQ(memory.read_u32(tok + 4).value(), 0xCCCCCCCCu);  // UINT: four bytes only
    const GuestAddr mc = static_cast<GuestAddr>(rd_ptr(out));
    EXPECT_TRUE(mgr.dxgi().find(mc) != nullptr);
    if (!is64) EXPECT_EQ(memory.read_u32(out + 4).value(), 0xCCCCCCCCu);  // a 32-bit pointer
    // MFGetDXGIDeviceManageMode: no device yet.
    const GuestAddr mode = alloc(4);
    EXPECT_EQ(call_dx("MFGetDXGIDeviceManageMode", {mc, mode}), kMfEDxgiDeviceNotInitialized);
    const GuestAddr dev = bridge->make_device(1);
    ASSERT_EQ(hr(MfIface::DxgiDeviceManager, mc, 7, {dev, rd32(tok)}), S_OK_HR);
    EXPECT_EQ(call_dx("MFGetDXGIDeviceManageMode", {mc, mode}), S_OK_HR);
    EXPECT_EQ(rd32(mode), kMfDxgiModeD3D11);
    // MFLockDXGIDeviceManager / MFUnlockDXGIDeviceManager.
    const GuestAddr pm = out_ptr();
    EXPECT_EQ(call_dx("MFLockDXGIDeviceManager", {0, pm}), S_OK_HR);
    EXPECT_NE(rd_ptr(pm), 0u);
    (void)release(MfIface::DxgiDeviceManager, static_cast<GuestAddr>(rd_ptr(pm)));
    EXPECT_EQ(call_dx("MFUnlockDXGIDeviceManager", {}), S_OK_HR);
    // MFCreateDXGISurfaceBuffer: REFIID by pointer, BOOL in a 4-byte slot.
    const GuestAddr tex = bridge->make_texture(dev, MfTextureDesc{176, 144, 1, 1, kDxgiFormatNV12, 0, 8, 0, 0});
    const GuestAddr mb = out_ptr();
    EXPECT_EQ(call_dx("MFCreateDXGISurfaceBuffer", {put_guid(kIidID3D11Texture2D), tex, 0, 0, mb}), S_OK_HR);
    const GuestAddr buffer = static_cast<GuestAddr>(rd_ptr(mb));
    ASSERT_NE(buffer, 0u);
    const GuestAddr mx = alloc(4);
    EXPECT_EQ(hr(MfIface::MediaBuffer, buffer, 7, {mx}), S_OK_HR);
    EXPECT_EQ(rd32(mx), 38016u);  // mf_dxgi_probe "nv12 GetMaxLength -> 00000000 38016"
    (void)release(MfIface::MediaBuffer, buffer);
    EXPECT_EQ(call_dx("MFCreateDXGISurfaceBuffer", {put_guid(kIidID3D11Texture2D), 0, 0, 0, mb}), E_POINTER_HR);
    EXPECT_EQ(call_dx("MFCreateDXGISurfaceBuffer", {put_guid(kIidID3D11Texture2D), tex, 0, 1, mb}), kMfEInvalidMediaType);
    // The format maps return the format itself.
    EXPECT_EQ(call_dx("MFMapDX9FormatToDXGIFormat", {0x3231564Eu /*NV12*/}), 103u);
    EXPECT_EQ(call_dx("MFMapDXGIFormatToDX9Format", {87}), 21u);
    // MFCreateVideoSampleAllocatorEx: by IID; an unknown IID E_NOINTERFACE.
    const GuestAddr ao = out_ptr();
    EXPECT_EQ(call_dx("MFCreateVideoSampleAllocatorEx", {put_guid(kIidIMFVideoSampleAllocatorCallback), ao}), S_OK_HR);
    const GuestAddr cb = static_cast<GuestAddr>(rd_ptr(ao));
    const GuestAddr fc = alloc(4);
    EXPECT_EQ(hr(MfIface::VideoSampleAllocatorCallback, cb, 4, {fc}), S_OK_HR);
    EXPECT_EQ(rd32(fc), 0u);  // mf_dxgi_probe "GetFreeSampleCount before init -> 00000000 0"
    (void)release(MfIface::VideoSampleAllocatorCallback, cb);
    EXPECT_EQ(call_dx("MFCreateVideoSampleAllocatorEx", {put_guid(kIidIMFDXGIBuffer), ao}), E_NOINTERFACE_HR);
    EXPECT_EQ(rd_ptr(ao), 0u);
    (void)release(MfIface::DxgiDeviceManager, mc);
    EXPECT_EQ(fake_refs(dev), 1u);
}

}  // namespace
