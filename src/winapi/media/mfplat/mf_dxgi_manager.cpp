// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_dxgi_manager.hpp"

#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_dxgi_guids.hpp"

#include <random>
#include <vector>

namespace vitreo::winapi::inline mfplat {

using namespace mfdxgi;

// ---------------------------------------------------------------------------
// MfDxgiDeviceManager
// ---------------------------------------------------------------------------

std::optional<MfIface> MfDxgiDeviceManager::query(const MfGuid& iid) const {
    // Recorded: QI answers IMFDXGIDeviceManager (and IUnknown) only;
    // IMFGetService and IMFAttributes are E_NOINTERFACE.
    if (iid == kIidIMFDXGIDeviceManager) return MfIface::DxgiDeviceManager;
    return std::nullopt;
}

u64 MfDxgiDeviceManager::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    // HANDLE arguments are pointer-sized (arg_ptr), UINT / BOOL 32-bit (arg32).
    switch (slot) {
        case 3: return close_handle(m.arg_ptr(1));
        case 4: return get_video_service(m, m.arg_ptr(1), m.arg_ptr(2), m.arg_ptr(3));
        case 5: return lock_device(m, m.arg_ptr(1), m.arg_ptr(2), m.arg_ptr(3), m.arg32(4) != 0);
        case 6: return open_handle(m, m.arg_ptr(1));
        case 7: return reset_device(m, m.arg_ptr(1), m.arg32(2));
        case 8: return test_device(m.arg_ptr(1));
        case 9: return unlock_device(m.arg_ptr(1), m.arg32(2) != 0);
        default: return 0x80004001u;  // E_NOTIMPL: no such slot
    }
}

void MfDxgiDeviceManager::on_final_release(Marshaler& m) {
    GuestAddr device = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        device = std::exchange(m_device, 0);
        m_handles.clear();
        m_owner = {};
        m_cancelled = true;
    }
    m_cv.notify_all();
    m_rt.release(m, device);  // the manager's one reference (recorded "d2 refcount after manager release -> 1")
}

void MfDxgiDeviceManager::cancel_waits() {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        m_cancelled = true;
    }
    m_cv.notify_all();
}

GuestAddr MfDxgiDeviceManager::device() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_device;
}

u64 MfDxgiDeviceManager::handles_opened() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_next_handle - 1;
}

usize MfDxgiDeviceManager::handles_open() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_handles.size();
}

u32 MfDxgiDeviceManager::handle_status_locked(u64 h) const {
    const auto it = m_handles.find(h);
    if (it == m_handles.end()) return kEHandle;  // recorded: unknown, NULL and closed handles
    if (it->second.generation != m_generation) return kMfEDxgiNewVideoDevice;
    return kSOk;
}

bool MfDxgiDeviceManager::any_locked_by_other_locked(std::thread::id self) const {
    if (m_owner == std::thread::id{} || m_owner == self) return false;
    for (const auto& [h, s] : m_handles)
        if (s.locked) return true;
    return false;
}

u32 MfDxgiDeviceManager::close_handle(u64 h) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        auto it = m_handles.find(h);
        // Recorded: a stale handle closes S_OK; twice -> E_HANDLE.
        if (it == m_handles.end()) return kEHandle;
        m_handles.erase(it);
        bool still = false;
        for (const auto& [k, s] : m_handles) still = still || s.locked;
        if (!still) m_owner = {};  // recorded: closing a locked handle frees the device lock
    }
    m_cv.notify_all();
    return kSOk;
}

u32 MfDxgiDeviceManager::open_handle(Marshaler& m, GuestAddr out) {
    if (out == 0) return kEPointer;  // deviation: Windows faults (recorded c0000005)
    u32 hr = kSOk;
    const u64 h = open_handle_host(hr);
    if (hr != kSOk) return hr;
    if (m.write_ptr(out, static_cast<GuestAddr>(h)).is_err()) {
        (void)close_handle(h);
        return kEPointer;
    }
    return kSOk;
}

u64 MfDxgiDeviceManager::open_handle_host(u32& hr) {
    std::lock_guard<std::mutex> lock(m_mu);
    // Recorded: OpenDeviceHandle before ResetDevice -> MF_E_DXGI_DEVICE_NOT_INITIALIZED.
    if (m_device == 0) {
        hr = kMfEDxgiDeviceNotInitialized;
        return 0;
    }
    // Nonzero, distinct, never reused within a manager; multiples of 4 like
    // kernel handles (an odd value is never one of ours).
    const u64 h = (m_next_handle++) << 2;
    m_handles[h] = HandleState{m_generation, false};
    hr = kSOk;
    return h;
}

u32 MfDxgiDeviceManager::reset_device(Marshaler& m, GuestAddr device, u32 token) {
    // Recorded order: wrong token and NULL device -> E_INVALIDARG; an object
    // without ID3D11Device -> E_NOINTERFACE.
    if (token != m_token || device == 0) return kEInvalidArg;
    const GuestAddr riid = m_rt.task_alloc(16);
    const GuestAddr out = m_rt.task_alloc(8);
    u32 hr = kEOutOfMemory;
    GuestAddr d3d = 0;
    if (riid != 0 && out != 0 && MfAttributeStore::write_guid(m, riid, kIidID3D11Device)) {
        (void)m.write_ptr(out, 0);
        hr = m_rt.query(m, device, riid, out);
        if (hr == kSOk) d3d = m.read_ptr(out).value_or(0);
    }
    m_rt.task_free(riid);
    m_rt.task_free(out);
    if (hr != kSOk || d3d == 0) return hr == kSOk ? kENoInterface : hr;
    GuestAddr drop = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (d3d == m_device) {
            drop = d3d;  // the same device: keep the one reference already held
        } else {
            drop = m_device;
            m_device = d3d;
            ++m_generation;  // every open handle is now stale
            // A stale handle's lock no longer holds the device.
            for (auto& [h, s] : m_handles) s.locked = false;
            m_owner = {};
        }
    }
    m_cv.notify_all();
    m_rt.release(m, drop);
    return kSOk;
}

u32 MfDxgiDeviceManager::test_device(u64 h) const {
    std::lock_guard<std::mutex> lock(m_mu);
    return handle_status_locked(h);
}

u32 MfDxgiDeviceManager::get_video_service(Marshaler& m, u64 h, GuestAddr riid, GuestAddr out) {
    GuestAddr device = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        const u32 st = handle_status_locked(h);
        if (st != kSOk) return st;
        device = m_device;
    }
    if (out == 0) return kEPointer;
    // Recorded: the device's own QueryInterface (ID3D11Device same, IDXGIDevice,
    // ID3D10Multithread, IUnknown; ID3D11VideoDevice / ID3D11DeviceContext /
    // IMFAttributes E_NOINTERFACE).
    return m_rt.query(m, device, riid, out);
}

u32 MfDxgiDeviceManager::lock_device(Marshaler& m, u64 h, GuestAddr riid, GuestAddr out, bool block) {
    const auto self = std::this_thread::get_id();
    GuestAddr device = 0;
    bool newly_locked = false;
    {
        std::unique_lock<std::mutex> lock(m_mu);
        for (;;) {
            const u32 st = handle_status_locked(h);
            if (st != kSOk) return st;
            if (!any_locked_by_other_locked(self)) break;
            // Recorded: another thread's lock -> MF_E_DXGI_VIDEO_DEVICE_LOCKED
            // at once without fBlock; with fBlock the call waits for it.
            if (!block) return kMfEDxgiVideoDeviceLocked;
            if (m_cancelled) return kMfEDxgiVideoDeviceLocked;
            m_cv.wait(lock);
        }
        if (out == 0) return kEPointer;  // recorded "LockDevice(a, NULL out) -> 80004003", nothing locked
        HandleState& s = m_handles[h];
        newly_locked = !s.locked;
        s.locked = true;  // a flag, not a count (recorded nested rows)
        m_owner = self;
        device = m_device;
    }
    const u32 hr = m_rt.query(m, device, riid, out);
    if (hr != kSOk && newly_locked) {
        // Recorded: a failed LockDevice leaves the device unlocked.
        (void)unlock_device(h, false);
    }
    return hr;
}

u32 MfDxgiDeviceManager::unlock_device(u64 h, bool save_state) {
    (void)save_state;  // Learn: "Reserved"; recorded TRUE -> S_OK
    {
        std::lock_guard<std::mutex> lock(m_mu);
        auto it = m_handles.find(h);
        if (it == m_handles.end()) return kEFail;          // recorded "UnlockDevice wrong handle -> 80004005"
        if (!it->second.locked) return kEInvalidArg;       // recorded "UnlockDevice without lock -> 80070057"
        it->second.locked = false;  // recorded: any thread may clear it
        bool still = false;
        for (const auto& [k, s] : m_handles) still = still || s.locked;
        if (!still) m_owner = {};
    }
    m_cv.notify_all();
    return kSOk;
}

// ---------------------------------------------------------------------------
// MfDxgiManagers
// ---------------------------------------------------------------------------

MfDxgiManagers::~MfDxgiManagers() = default;

u32 MfDxgiManagers::token() {
    std::lock_guard<std::mutex> lock(m_mu);
    if (m_token == 0) {
        std::random_device rd;
        while (m_token == 0) m_token = rd();
    }
    return m_token;
}

u32 MfDxgiManagers::create(Marshaler& m, GuestAddr token_out, GuestAddr out) {
    if (token_out == 0 || out == 0) return kEPointer;
    const u32 t = token();
    auto obj = std::make_shared<MfDxgiDeviceManager>(m_rt, t);
    const GuestAddr cell = m_rt.table.create(m, obj, MfIface::DxgiDeviceManager);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return kEOutOfMemory;
    }
    if (m.write_u32(token_out, t).is_err() || m.write_ptr(out, cell).is_err()) {
        (void)m_rt.table.release(m, cell);
        return kEPointer;
    }
    return kSOk;
}

u32 MfDxgiManagers::lock_process_manager(Marshaler& m, GuestAddr token_out, GuestAddr out) {
    if (out == 0) return kEPointer;
    const u32 t = token();
    GuestAddr cell = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (!m_process) {
            auto obj = std::make_shared<MfDxgiDeviceManager>(m_rt, t);
            if (m_rt.table.create(m, obj, MfIface::DxgiDeviceManager) == 0) return kEOutOfMemory;
            m_process = obj;
        }
        cell = m_rt.table.primary_cell(*m_process);
        ++m_process_locks;
    }
    if (cell == 0) return kEOutOfMemory;
    (void)m_rt.table.add_ref(cell);
    // Recorded "MFLockDXGIDeviceManager(NULL token) -> 00000000": the token is optional.
    if (token_out != 0) (void)m.write_u32(token_out, t);
    (void)m.write_ptr(out, cell);
    return kSOk;
}

u32 MfDxgiManagers::unlock_process_manager() {
    std::lock_guard<std::mutex> lock(m_mu);
    if (m_process_locks != 0) --m_process_locks;
    return kSOk;  // recorded: unbalanced calls S_OK too
}

std::shared_ptr<MfDxgiDeviceManager> MfDxgiManagers::find(GuestAddr cell) const {
    return m_rt.table.find_as<MfDxgiDeviceManager>(cell);
}

u32 MfDxgiManagers::manage_mode(Marshaler& m, GuestAddr manager, GuestAddr mode_out) {
    // Recorded: NULL manager -> E_INVALIDARG; a non-manager -> E_NOINTERFACE;
    // a manager without a device -> MF_E_DXGI_DEVICE_NOT_INITIALIZED (also
    // with a NULL mode pointer); outputs untouched on failure.
    if (manager == 0) return kEInvalidArg;
    const GuestAddr riid = m_rt.task_alloc(16);
    const GuestAddr out = m_rt.task_alloc(8);
    u32 hr = kEOutOfMemory;
    GuestAddr mgr = 0;
    if (riid != 0 && out != 0 && MfAttributeStore::write_guid(m, riid, kIidIMFDXGIDeviceManager)) {
        (void)m.write_ptr(out, 0);
        hr = m_rt.query(m, manager, riid, out);
        if (hr == kSOk) mgr = m.read_ptr(out).value_or(0);
    }
    if (hr != kSOk || mgr == 0) {
        m_rt.task_free(riid);
        m_rt.task_free(out);
        return hr == kSOk ? kENoInterface : hr;
    }
    u32 result = kSOk;
    if (auto own = find(mgr)) {
        if (own->device() == 0) result = kMfEDxgiDeviceNotInitialized;
    } else {
        // A guest-implemented manager: its OpenDeviceHandle says whether it
        // has a device (provisional: Learn names only the outcome).
        (void)m.write_ptr(out, 0);
        const u64 open_args[2] = {mgr, out};
        result = m_rt.call(m, mgr, 6, open_args, 2);
        if (result == kSOk) {
            const GuestAddr h = m.read_ptr(out).value_or(0);
            const u64 close_args[2] = {mgr, h};
            (void)m_rt.call(m, mgr, 3, close_args, 2);
        }
    }
    m_rt.release(m, mgr);
    m_rt.task_free(riid);
    m_rt.task_free(out);
    if (result != kSOk) return result;
    if (mode_out == 0) return kEPointer;
    return m.write_u32(mode_out, kMfDxgiModeD3D11).is_ok() ? kSOk : kEPointer;
}

void MfDxgiManagers::shutdown(Marshaler& m) {
    std::shared_ptr<MfDxgiDeviceManager> p;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        p = std::move(m_process);
    }
    if (p) (void)m_rt.table.release_object(m, p);
}

// ---------------------------------------------------------------------------
// Device access for components
// ---------------------------------------------------------------------------

namespace {

/// OpenDeviceHandle on @p manager (Vitreo's directly, a guest's through slot 6).
u32 open_manager_handle(MfRuntime& rt, const std::shared_ptr<MfDxgiDeviceManager>& own, Marshaler& m,
                        GuestAddr manager, GuestAddr out_cell, u64& handle) {
    u32 hr = kSOk;
    if (own) {
        handle = own->open_handle_host(hr);
        return hr;
    }
    (void)m.write_ptr(out_cell, 0);
    const u64 args[2] = {manager, out_cell};
    hr = rt.call(m, manager, 6, args, 2);
    handle = hr == kSOk ? m.read_ptr(out_cell).value_or(0) : 0;
    return hr;
}

/// LockDevice(handle, IID_ID3D11Device, fBlock TRUE); @p scratch holds the
/// riid (16 bytes) and the out pointer (8).
u32 lock_manager_handle(MfRuntime& rt, const std::shared_ptr<MfDxgiDeviceManager>& own, Marshaler& m,
                        GuestAddr manager, u64 handle, GuestAddr scratch, GuestAddr& device) {
    device = 0;
    (void)m.write_ptr(scratch + 16, 0);
    u32 hr = kSOk;
    if (own) {
        hr = own->lock_device(m, handle, scratch, scratch + 16, true);
    } else {
        const u64 args[5] = {manager, handle, scratch, scratch + 16, 1};
        hr = rt.call(m, manager, 5, args, 5);
    }
    if (hr == kSOk) device = m.read_ptr(scratch + 16).value_or(0);
    return hr;
}

void close_manager_handle(MfRuntime& rt, const std::shared_ptr<MfDxgiDeviceManager>& own, Marshaler& m,
                          GuestAddr manager, u64 handle) {
    if (own) {
        (void)own->close_handle(handle);
        return;
    }
    const u64 args[2] = {manager, handle};
    (void)rt.call(m, manager, 3, args, 2);
}

void unlock_manager_handle(MfRuntime& rt, const std::shared_ptr<MfDxgiDeviceManager>& own, Marshaler& m,
                           GuestAddr manager, u64 handle) {
    if (own) {
        (void)own->unlock_device(handle, false);
        return;
    }
    const u64 args[3] = {manager, handle, 0};
    (void)rt.call(m, manager, 9, args, 3);
}

}  // namespace

u32 mf_lock_manager_device(MfRuntime& rt, MfDxgiManagers& managers, Marshaler& m, GuestAddr manager,
                           MfLockedDevice& out) {
    out = MfLockedDevice{manager, 0, 0};
    const GuestAddr scratch = rt.task_alloc(kMfLockScratchBytes);
    if (scratch == 0) return kEOutOfMemory;
    u32 hr = kEOutOfMemory;
    if (MfAttributeStore::write_guid(m, scratch, kIidID3D11Device)) {
        const auto own = managers.find(manager);
        for (int attempt = 0; attempt < 2; ++attempt) {
            hr = open_manager_handle(rt, own, m, manager, scratch + 16, out.handle);
            if (hr != kSOk) break;
            hr = lock_manager_handle(rt, own, m, manager, out.handle, scratch, out.device);
            if (hr == kSOk) break;
            // A stale handle (ResetDevice to another device): close and reopen once.
            close_manager_handle(rt, own, m, manager, out.handle);
            out.handle = 0;
            if (hr != kMfEDxgiNewVideoDevice) break;
        }
    }
    rt.task_free(scratch);
    return hr;
}

void mf_unlock_manager_device(MfRuntime& rt, MfDxgiManagers& managers, Marshaler& m, MfLockedDevice& locked) {
    if (locked.manager == 0 || locked.handle == 0) return;
    rt.release(m, std::exchange(locked.device, 0));
    const auto own = managers.find(locked.manager);
    unlock_manager_handle(rt, own, m, locked.manager, locked.handle);
    close_manager_handle(rt, own, m, locked.manager, locked.handle);
    locked.handle = 0;
}

u32 mf_lock_held_device(MfRuntime& rt, MfDxgiManagers& managers, Marshaler& m, GuestAddr manager, u64& handle,
                        GuestAddr scratch, MfLockedDevice& out) {
    out = MfLockedDevice{manager, 0, 0};
    if (manager == 0 || scratch == 0) return kEPointer;
    if (!MfAttributeStore::write_guid(m, scratch, kIidID3D11Device)) return kEPointer;
    const auto own = managers.find(manager);
    u32 hr = kEHandle;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (handle == 0) {
            hr = open_manager_handle(rt, own, m, manager, scratch + 16, handle);
            if (hr != kSOk) {
                handle = 0;
                break;
            }
        }
        hr = lock_manager_handle(rt, own, m, manager, handle, scratch, out.device);
        if (hr == kSOk) {
            out.handle = handle;
            break;
        }
        // Learn IMFDXGIDeviceManager::LockDevice: MF_E_DXGI_NEW_VIDEO_DEVICE
        // means "the device handle is invalid ... close the handle and open a
        // new one" (ResetDevice to another device); anything else is the answer.
        if (hr != kMfEDxgiNewVideoDevice) break;
        close_manager_handle(rt, own, m, manager, handle);
        handle = 0;
    }
    return hr;
}

void mf_unlock_held_device(MfRuntime& rt, MfDxgiManagers& managers, Marshaler& m, MfLockedDevice& locked) {
    if (locked.manager == 0 || locked.handle == 0) return;
    rt.release(m, std::exchange(locked.device, 0));
    unlock_manager_handle(rt, managers.find(locked.manager), m, locked.manager, locked.handle);
    locked.handle = 0;
}

}  // namespace vitreo::winapi::mfplat
