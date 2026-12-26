// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_dxgi_manager.hpp
/// @brief IMFDXGIDeviceManager and its factories MFCreateDXGIDeviceManager,
/// MFLockDXGIDeviceManager / MFUnlockDXGIDeviceManager,
/// MFGetDXGIDeviceManageMode. Staged for M7: create_mfplat_thunks keeps
/// refusing them; ctest reaches them through create_mfplat_dxgi_exports.
///
/// Contract sources: Learn IMFDXGIDeviceManager (every method),
/// MFCreateDXGIDeviceManager, MFLockDXGIDeviceManager,
/// MFUnlockDXGIDeviceManager, MFGetDXGIDeviceManageMode; SDK 10.0.26100
/// mfobjects.h (vtable), mfapi.h (MF_E_DXGI_*), and the rows Learn leaves
/// open from tests/oracle_data/mf_dxgi_probe{64,32}.expected
/// ("== IMFDXGIDeviceManager") and mf_m4_dxgi_probe ("== Manager refs",
/// "== Manager lock and device lock", "== Manager mode"):
///  - one reset token for the process, the same for every manager;
///  - the manager holds one reference on the device (its ID3D11Device
///    interface), not the device's multithread protection, which ResetDevice
///    leaves as it is;
///  - GetVideoService is the device's QueryInterface;
///  - the device lock is one flag per handle, not a count, re-entrant
///    across handles on the owning thread; another thread gets
///    MF_E_DXGI_VIDEO_DEVICE_LOCKED or waits (fBlock); a failed LockDevice
///    leaves nothing locked; UnlockDevice clears the flag whatever thread
///    calls it; CloseDeviceHandle of a locked handle releases its lock;
///  - after ResetDevice to another device every older handle is stale
///    (MF_E_DXGI_NEW_VIDEO_DEVICE) until closed.
/// Deviation: OpenDeviceHandle(NULL) faults on Windows; it is E_POINTER here.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

namespace vitreo::winapi::inline mfplat {

class MfDxgiDeviceManager final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::DxgiManager;
    MfDxgiDeviceManager(MfRuntime& rt, u32 token) : m_rt(rt), m_token(token) {}

    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    [[nodiscard]] u32 close_handle(u64 h);
    [[nodiscard]] u32 get_video_service(Marshaler& m, u64 h, GuestAddr riid, GuestAddr out);
    [[nodiscard]] u32 lock_device(Marshaler& m, u64 h, GuestAddr riid, GuestAddr out, bool block);
    /// Writes the new HANDLE (pointer-sized) to @p out.
    [[nodiscard]] u32 open_handle(Marshaler& m, GuestAddr out);
    [[nodiscard]] u32 reset_device(Marshaler& m, GuestAddr device, u32 token);
    [[nodiscard]] u32 test_device(u64 h) const;
    [[nodiscard]] u32 unlock_device(u64 h, bool save_state);
    /// The ID3D11Device* held, 0 before ResetDevice (no reference).
    [[nodiscard]] GuestAddr device() const;

    /// Host use (sample allocator, decoders): OpenDeviceHandle without guest
    /// memory. 0 when there is no device.
    [[nodiscard]] u64 open_handle_host(u32& hr);
    /// Wakes every blocked LockDevice (final release).
    void cancel_waits();
    // Test hooks: handles ever opened, handles open now.
    [[nodiscard]] u64 handles_opened() const;
    [[nodiscard]] usize handles_open() const;

private:
    struct HandleState {
        u64 generation{0};  // the device generation it was opened on
        bool locked{false};
    };
    [[nodiscard]] u32 handle_status_locked(u64 h) const;  // S_OK / E_HANDLE / MF_E_DXGI_NEW_VIDEO_DEVICE
    [[nodiscard]] bool any_locked_by_other_locked(std::thread::id self) const;

    MfRuntime& m_rt;
    const u32 m_token;
    mutable std::mutex m_mu;
    std::condition_variable m_cv;
    GuestAddr m_device{0};  // ID3D11Device*, one reference
    u64 m_generation{0};    // bumped by every ResetDevice to another device
    u64 m_next_handle{1};
    std::map<u64, HandleState> m_handles;
    std::thread::id m_owner{};  // the thread holding the device lock (any handle locked)
    bool m_cancelled{false};
};

/// The factories of mfapi.h.
class MfDxgiManagers {
public:
    explicit MfDxgiManagers(MfRuntime& rt) : m_rt(rt) {}
    ~MfDxgiManagers();
    MfDxgiManagers(const MfDxgiManagers&) = delete;
    MfDxgiManagers& operator=(const MfDxgiManagers&) = delete;

    /// MFCreateDXGIDeviceManager(UINT* resetToken, IMFDXGIDeviceManager**).
    [[nodiscard]] u32 create(Marshaler& m, GuestAddr token_out, GuestAddr out);
    /// MFLockDXGIDeviceManager(UINT* pResetToken optional, IMFDXGIDeviceManager**):
    /// the one process manager, made on first use, AddRef'd per call.
    [[nodiscard]] u32 lock_process_manager(Marshaler& m, GuestAddr token_out, GuestAddr out);
    /// MFUnlockDXGIDeviceManager(): S_OK, balanced or not (recorded).
    [[nodiscard]] u32 unlock_process_manager();
    /// MFGetDXGIDeviceManageMode(IUnknown*, MF_DXGI_DEVICE_MANAGER_MODE*).
    [[nodiscard]] u32 manage_mode(Marshaler& m, GuestAddr manager, GuestAddr mode_out);
    /// A Vitreo manager behind cell @p cell (any of its interfaces), or null.
    [[nodiscard]] std::shared_ptr<MfDxgiDeviceManager> find(GuestAddr cell) const;
    /// The process-wide reset token (nonzero, chosen once).
    [[nodiscard]] u32 token();
    /// Releases the process manager's host reference (MfPlatManager teardown).
    void shutdown(Marshaler& m);

private:
    MfRuntime& m_rt;
    std::mutex m_mu;
    u32 m_token{0};
    std::shared_ptr<MfDxgiDeviceManager> m_process;  // the host holds one reference
    u32 m_process_locks{0};
};

/// A device a component locked through a DXGI device manager (Learn
/// "Supporting Direct3D 11 Video Decoding in Media Foundation": components
/// open a handle, LockDevice(TRUE) around their device use, UnlockDevice).
/// Works on Vitreo's managers directly and on a guest's through its vtable.
struct MfLockedDevice {
    GuestAddr manager{0};  // IMFDXGIDeviceManager* (not owned)
    u64 handle{0};
    GuestAddr device{0};   // ID3D11Device*, one reference while locked
};
/// OpenDeviceHandle, LockDevice(IID_ID3D11Device, fBlock TRUE); on
/// MF_E_DXGI_NEW_VIDEO_DEVICE the handle is closed and reopened once.
[[nodiscard]] u32 mf_lock_manager_device(MfRuntime& rt, MfDxgiManagers& managers, Marshaler& m, GuestAddr manager,
                                         MfLockedDevice& out);
/// UnlockDevice, the device reference, CloseDeviceHandle.
void mf_unlock_manager_device(MfRuntime& rt, MfDxgiManagers& managers, Marshaler& m, MfLockedDevice& locked);
/// Task memory a held-handle lock needs (riid 16 bytes, out pointer 8).
inline constexpr u64 kMfLockScratchBytes = 32;
/// LockDevice(IID_ID3D11Device, fBlock TRUE) through @p handle, a handle the
/// caller keeps open across its uses (a decoder's handle from SET_D3D_MANAGER,
/// so no per-frame OpenDeviceHandle / CloseDeviceHandle). On
/// MF_E_DXGI_NEW_VIDEO_DEVICE the handle is closed, reopened once and
/// @p handle updated (0 when the reopen failed); 0 opens one first.
/// @p scratch: kMfLockScratchBytes of task memory.
[[nodiscard]] u32 mf_lock_held_device(MfRuntime& rt, MfDxgiManagers& managers, Marshaler& m, GuestAddr manager,
                                      u64& handle, GuestAddr scratch, MfLockedDevice& out);
/// UnlockDevice and the device reference; the handle stays open.
void mf_unlock_held_device(MfRuntime& rt, MfDxgiManagers& managers, Marshaler& m, MfLockedDevice& locked);

}  // namespace vitreo::winapi::mfplat
