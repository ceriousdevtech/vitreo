// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_dxgi_exports.hpp"

#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_dxgi_buffer.hpp"
#include "winapi/media/mfplat/mf_dxgi_manager.hpp"
#include "winapi/media/mfplat/mf_video_sample_allocator.hpp"
#include "winapi/media/mfplat/mf_export_args.hpp"

namespace vitreo::winapi::inline mfplat {

using mfx::Args;
using mfx::Builder;

DllExports create_mfplat_dxgi_exports(MfPlatManager& mgr) {
    DllExports exports;
    Builder b{exports};
    MfDxgiManagers& dx = mgr.dxgi();

    // HRESULT MFCreateDXGIDeviceManager(UINT* resetToken, IMFDXGIDeviceManager** ppDeviceManager)
    b.hr("MFCreateDXGIDeviceManager", "pp", [&dx](Marshaler& m, const Args& a) { return dx.create(m, a.p(0), a.p(1)); });
    // HRESULT MFLockDXGIDeviceManager(UINT* pResetToken, IMFDXGIDeviceManager** ppManager)
    b.hr("MFLockDXGIDeviceManager", "pp",
         [&dx](Marshaler& m, const Args& a) { return dx.lock_process_manager(m, a.p(0), a.p(1)); });
    // HRESULT MFUnlockDXGIDeviceManager()
    b.hr("MFUnlockDXGIDeviceManager", "", [&dx](Marshaler&, const Args&) { return dx.unlock_process_manager(); });
    // HRESULT MFGetDXGIDeviceManageMode(IUnknown* pDeviceManager, MF_DXGI_DEVICE_MANAGER_MODE* mode)
    b.hr("MFGetDXGIDeviceManageMode", "pp",
         [&dx](Marshaler& m, const Args& a) { return dx.manage_mode(m, a.p(0), a.p(1)); });
    MfRuntime& rt = mgr.runtime();
    // HRESULT MFCreateDXGISurfaceBuffer(REFIID riid, IUnknown* punkSurface, UINT uSubresourceIndex,
    //     BOOL fBottomUpWhenLinear, IMFMediaBuffer** ppBuffer)
    b.hr("MFCreateDXGISurfaceBuffer", "ppddp", [&rt](Marshaler& m, const Args& a) {
        return mf_create_dxgi_surface_buffer(rt, m, a.p(0), a.p(1), a.d(2), a.d(3) != 0, a.p(4));
    });
    // DXGI_FORMAT MFMapDX9FormatToDXGIFormat(DWORD dx9)
    b.hr("MFMapDX9FormatToDXGIFormat", "d", [](Marshaler&, const Args& a) { return mf_map_dx9_to_dxgi(a.d(0)); });
    // DWORD MFMapDXGIFormatToDX9Format(DXGI_FORMAT dx11)
    b.hr("MFMapDXGIFormatToDX9Format", "d", [](Marshaler&, const Args& a) { return mf_map_dxgi_to_dx9(a.d(0)); });
    // HRESULT MFCreateVideoSampleAllocatorEx(REFIID riid, void** ppSampleAllocator)
    b.hr("MFCreateVideoSampleAllocatorEx", "pp", [&mgr](Marshaler& m, const Args& a) {
        return mf_create_video_sample_allocator(mgr, m, a.p(0), a.p(1));
    });
    return exports;
}

} // namespace vitreo::winapi::mfplat
