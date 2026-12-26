// SPDX-License-Identifier: LGPL-2.1-only

/// @file dxva2_device_manager.hpp
/// @brief dxva2.dll's Direct3D 9 device manager: IDirect3DDeviceManager9 and
/// DXVA2CreateDirect3DDeviceManager9. Staged for M7: reached from ctest
/// through create_dxva2_exports only.
///
/// Contract sources: Learn "Direct3D Device Manager",
/// DXVA2CreateDirect3DDeviceManager9, IDirect3DDeviceManager9 (ResetDevice,
/// OpenDeviceHandle, CloseDeviceHandle, TestDevice, LockDevice,
/// UnlockDevice, GetVideoService); SDK 10.0.26100 dxva2api.h (vtable,
/// DXVA2_E_*); and the rows of tests/oracle_data/mf_m6_session_probe{64,32}
/// .expected "== DXVA2 manager" (winoracle-gpu, RTX 4080):
///  - one reset token for the process, the same for every manager;
///    DXVA2CreateDirect3DDeviceManager9(token, NULL) E_POINTER;
///  - QI answers IDirect3DDeviceManager9 (and IUnknown) only;
///  - OpenDeviceHandle before ResetDevice DXVA2_E_NOT_INITIALIZED (also
///    with a NULL out); handles are distinct, unknown ones E_HANDLE;
///  - ResetDevice with a wrong token E_INVALIDARG; EVERY ResetDevice, the
///    same device included, makes the open handles stale
///    (DXVA2_E_NEW_VIDEO_DEVICE) until closed; a held lock survives it;
///  - the device lock belongs to one handle: another handle, or the same
///    one again, gets DXVA2_E_VIDEO_DEVICE_LOCKED without fBlock and waits
///    with it (Learn: fBlock can deadlock); the lock check comes before the
///    stale-handle check; UnlockDevice of a handle that does not hold it
///    E_INVALIDARG; CloseDeviceHandle of the holder frees the lock;
///  - LockDevice hands out the device ResetDevice was given, AddRef'd;
///  - GetVideoService(IDirect3DDevice9) E_NOINTERFACE.
/// Deviations (each pinned by Dxva2ManagerTest.ManagerRowsReplay):
///  - NULL pointers Windows dereferences (OpenDeviceHandle after a reset,
///    ResetDevice(NULL), LockDevice(NULL out)) are E_POINTER here.
///    LockDevice(NULL out) takes the lock first, as Windows does before it
///    faults (recorded: the next LockDevice of that handle is LOCKED).
///  - GetVideoService for IDirectXVideoDecoderService,
///    IDirectXVideoProcessorService, IDirectXVideoAccelerationService and
///    IUnknown is E_NOINTERFACE with a one-time UNIMPLEMENTED line
///    (the DXVA2 video services are refused); Windows answers S_OK.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <condition_variable>
#include <map>
#include <mutex>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline evr {

namespace dxva2 {
inline constexpr u32 kDxva2ENotInitialized = 0x80041000u;   // DXVA2_E_NOT_INITIALIZED
inline constexpr u32 kDxva2ENewVideoDevice = 0x80041001u;   // DXVA2_E_NEW_VIDEO_DEVICE
inline constexpr u32 kDxva2EVideoDeviceLocked = 0x80041002u; // DXVA2_E_VIDEO_DEVICE_LOCKED
inline constexpr u32 kEHandle = 0x80070006u;                 // E_HANDLE
}  // namespace dxva2

class MfD3D9DeviceManagerObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::D3D9Manager;
    MfD3D9DeviceManagerObject(MfRuntime& rt, u32 token) : m_rt(rt), m_token(token) {}

    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    [[nodiscard]] u32 reset_device(Marshaler& m, GuestAddr device, u32 token);
    /// Writes the new HANDLE (pointer-sized) to @p out.
    [[nodiscard]] u32 open_handle(Marshaler& m, GuestAddr out);
    [[nodiscard]] u32 close_handle(u64 h);
    [[nodiscard]] u32 test_device(u64 h) const;
    [[nodiscard]] u32 lock_device(Marshaler& m, u64 h, GuestAddr out, bool block);
    [[nodiscard]] u32 unlock_device(u64 h, bool save_state);
    [[nodiscard]] u32 get_video_service(Marshaler& m, u64 h, GuestAddr riid, GuestAddr out);

    /// The reset token (DXVA2CreateDirect3DDeviceManager9's *pResetToken).
    [[nodiscard]] u32 token() const { return m_token; }
    /// The IDirect3DDevice9* held (no reference), 0 before ResetDevice.
    [[nodiscard]] GuestAddr device() const;
    /// Host use (the EVR's sample allocator): OpenDeviceHandle without guest
    /// memory; 0 with @p hr set when there is no device.
    [[nodiscard]] u64 open_handle_host(u32& hr);
    /// LockDevice(fBlock TRUE) for a host component: the device without a
    /// reference in @p device.
    [[nodiscard]] u32 lock_host(u64 h, GuestAddr& device);

private:
    struct HandleState {
        u64 generation{0};
    };
    [[nodiscard]] u32 handle_status_locked(u64 h) const;  // S_OK / E_HANDLE / DXVA2_E_NEW_VIDEO_DEVICE
    /// Waits for the lock (or refuses), then takes it for @p h.
    [[nodiscard]] u32 acquire_locked(std::unique_lock<std::mutex>& lock, u64 h, bool block);

    MfRuntime& m_rt;
    const u32 m_token;
    mutable std::mutex m_mu;
    std::condition_variable m_cv;
    GuestAddr m_device{0};  // IDirect3DDevice9*, one reference
    u64 m_generation{0};    // bumped by every ResetDevice
    u64 m_next_handle{1};
    std::map<u64, HandleState> m_handles;
    u64 m_holder{0};        // the handle holding the device lock, 0 = none
    bool m_cancelled{false};
};

/// DXVA2CreateDirect3DDeviceManager9(UINT* pResetToken, IDirect3DDeviceManager9** ppDeviceManager).
/// A new device manager with the process token; its
/// IDirect3DDeviceManager9 cell (one reference), 0 when out of memory.
[[nodiscard]] GuestAddr mf_dxva2_new_manager_cell(MfPlatManager& mgr, Marshaler& m);

[[nodiscard]] u32 mf_dxva2_create_device_manager9(MfPlatManager& mgr, Marshaler& m, GuestAddr token, GuestAddr out);

}  // namespace vitreo::winapi::evr
