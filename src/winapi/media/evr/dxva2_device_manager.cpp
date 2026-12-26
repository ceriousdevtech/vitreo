// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/evr/dxva2_device_manager.hpp"

#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mf/mf_topology.hpp"
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "vitreo/graphics_iids.hpp"

#include <atomic>
#include <cstdio>
#include <random>
#include <utility>

namespace vitreo::winapi::inline evr {

using namespace dxva2;

namespace {

constexpr u32 kSOk = 0;
constexpr u32 kENoInterface = 0x80004002u;
constexpr u32 kEPointer = 0x80004003u;
constexpr u32 kEInvalidArg = 0x80070057u;
constexpr u32 kEOutOfMemory = 0x8007000Eu;

std::atomic<bool> g_logged_services{false};

}  // namespace

std::optional<MfIface> MfD3D9DeviceManagerObject::query(const MfGuid& iid) const {
    // Recorded "DXVA2 manager interfaces: IID_IDirect3DDeviceManager9".
    if (iid == mfsession::IID_IDirect3DDeviceManager9) return MfIface::D3D9DeviceManager;
    return std::nullopt;
}

u64 MfD3D9DeviceManagerObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    // dxva2api.h order. HANDLE arguments are pointer-sized, UINT / BOOL 32-bit.
    switch (slot) {
        case 3: return reset_device(m, m.arg_ptr(1), m.arg32(2));
        case 4: return open_handle(m, m.arg_ptr(1));
        case 5: return close_handle(m.arg_ptr(1));
        case 6: return test_device(m.arg_ptr(1));
        case 7: return lock_device(m, m.arg_ptr(1), m.arg_ptr(2), m.arg32(3) != 0);
        case 8: return unlock_device(m.arg_ptr(1), m.arg32(2) != 0);
        case 9: return get_video_service(m, m.arg_ptr(1), m.arg_ptr(2), m.arg_ptr(3));
        default: return 0x80004001u;  // E_NOTIMPL: no such slot
    }
}

void MfD3D9DeviceManagerObject::on_final_release(Marshaler& m) {
    GuestAddr device = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        device = std::exchange(m_device, 0);
        m_handles.clear();
        m_holder = 0;
        m_cancelled = true;
    }
    m_cv.notify_all();
    m_rt.release(m, device);
}

GuestAddr MfD3D9DeviceManagerObject::device() const {
    std::lock_guard<std::mutex> lock(m_mu);
    return m_device;
}

u32 MfD3D9DeviceManagerObject::handle_status_locked(u64 h) const {
    const auto it = m_handles.find(h);
    if (it == m_handles.end()) return kEHandle;  // recorded "TestDevice(bogus) -> 80070006", closed / NULL alike
    if (it->second.generation != m_generation) return kDxva2ENewVideoDevice;
    return kSOk;
}

u32 MfD3D9DeviceManagerObject::reset_device(Marshaler& m, GuestAddr device, u32 token) {
    if (device == 0) return kEPointer;            // deviation: Windows faults (recorded c0000005)
    if (token != m_token) return kEInvalidArg;    // recorded "ResetDevice(wrong token) -> 80070057"
    const GuestAddr riid = m_rt.task_alloc(16);
    const GuestAddr out = m_rt.task_alloc(8);
    u32 hr = kEOutOfMemory;
    GuestAddr d3d = 0;
    if (riid != 0 && out != 0 && MfAttributeStore::write_guid(m, riid, kIID_IDirect3DDevice9)) {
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
        drop = std::exchange(m_device, d3d);
        // Recorded "ResetDevice same device again" then "TestDevice after
        // reset -> 80041001": every reset makes the open handles stale; the
        // lock holder keeps the lock ("LockDevice after reset -> 80041002").
        ++m_generation;
    }
    m_cv.notify_all();
    m_rt.release(m, drop);
    return kSOk;
}

u64 MfD3D9DeviceManagerObject::open_handle_host(u32& hr) {
    std::lock_guard<std::mutex> lock(m_mu);
    if (m_device == 0) {
        hr = kDxva2ENotInitialized;  // recorded "OpenDeviceHandle before ResetDevice -> 80041000"
        return 0;
    }
    // Nonzero, distinct, never reused within a manager; multiples of 4.
    const u64 h = (m_next_handle++) << 2;
    m_handles[h] = HandleState{m_generation};
    hr = kSOk;
    return h;
}

u32 MfD3D9DeviceManagerObject::open_handle(Marshaler& m, GuestAddr out) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        // Recorded "OpenDeviceHandle(NULL) -> 80041000" before a device.
        if (m_device == 0) return kDxva2ENotInitialized;
    }
    if (out == 0) return kEPointer;  // deviation: Windows writes through it
    u32 hr = kSOk;
    const u64 h = open_handle_host(hr);
    if (hr != kSOk) return hr;
    if (m.write_ptr(out, static_cast<GuestAddr>(h)).is_err()) {
        (void)close_handle(h);
        return kEPointer;
    }
    return kSOk;
}

u32 MfD3D9DeviceManagerObject::close_handle(u64 h) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        auto it = m_handles.find(h);
        // Recorded: "CloseDeviceHandle again" and "(NULL)" -> E_HANDLE; a
        // stale handle closes S_OK.
        if (it == m_handles.end()) return kEHandle;
        m_handles.erase(it);
        if (m_holder == h) m_holder = 0;  // the holder's lock goes with it
    }
    m_cv.notify_all();
    return kSOk;
}

u32 MfD3D9DeviceManagerObject::test_device(u64 h) const {
    std::lock_guard<std::mutex> lock(m_mu);
    return handle_status_locked(h);
}

u32 MfD3D9DeviceManagerObject::acquire_locked(std::unique_lock<std::mutex>& lock, u64 h, bool block) {
    for (;;) {
        if (m_handles.find(h) == m_handles.end()) return kEHandle;
        if (m_holder == 0) break;
        // Recorded "LockDevice(second handle, no block)" and "(same handle
        // again)" -> 80041002 while a handle holds it, also after a reset.
        if (!block || m_cancelled) return kDxva2EVideoDeviceLocked;
        m_cv.wait(lock);
    }
    if (const u32 st = handle_status_locked(h); st != kSOk) return st;
    m_holder = h;
    return kSOk;
}

u32 MfD3D9DeviceManagerObject::lock_device(Marshaler& m, u64 h, GuestAddr out, bool block) {
    GuestAddr device = 0;
    {
        std::unique_lock<std::mutex> lock(m_mu);
        if (const u32 st = acquire_locked(lock, h, block); st != kSOk) return st;
        device = m_device;
    }
    // Windows takes the lock before it writes *ppDevice (recorded: after
    // "LockDevice(NULL out): exception" the handle still holds the lock).
    if (out == 0) return kEPointer;
    m_rt.add_ref(m, device);
    if (m.write_ptr(out, device).is_err()) {
        m_rt.release(m, device);
        return kEPointer;
    }
    return kSOk;
}

u32 MfD3D9DeviceManagerObject::lock_host(u64 h, GuestAddr& device) {
    std::unique_lock<std::mutex> lock(m_mu);
    if (const u32 st = acquire_locked(lock, h, true); st != kSOk) return st;
    device = m_device;
    return kSOk;
}

u32 MfD3D9DeviceManagerObject::unlock_device(u64 h, bool save_state) {
    (void)save_state;  // Learn: "Reserved"
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (m_handles.find(h) == m_handles.end()) return kEHandle;
        // Recorded "UnlockDevice(second handle)" / "UnlockDevice again" -> E_INVALIDARG.
        if (m_holder != h) return kEInvalidArg;
        m_holder = 0;
    }
    m_cv.notify_all();
    return kSOk;
}

u32 MfD3D9DeviceManagerObject::get_video_service(Marshaler& m, u64 h, GuestAddr riid, GuestAddr out) {
    {
        std::lock_guard<std::mutex> lock(m_mu);
        if (const u32 st = handle_status_locked(h); st != kSOk) return st;
    }
    if (out == 0 || riid == 0) return kEPointer;
    (void)m.write_ptr(out, 0);
    MfGuid iid{};
    if (!MfAttributeStore::read_guid(m, riid, iid)) return kEPointer;
    using namespace mfsession;
    if (iid == IID_IDirectXVideoDecoderService || iid == IID_IDirectXVideoProcessorService ||
        iid == IID_IDirectXVideoAccelerationService || iid == MfObjectTable::iid(MfIface::Unknown)) {
        if (!g_logged_services.exchange(true)) {
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED dxva2.dll!IDirect3DDeviceManager9::GetVideoService: "
                         "DXVA2 video decoder / processor services refused (decision 8)\n");
        }
    }
    // Recorded "GetVideoService(IDirect3DDevice9) -> 80004002".
    return kENoInterface;
}

namespace {
u32 process_token(MfPlatManager& mgr) {
    auto& st = mgr.session_state();
    u32 t = st.dxva2_token.load();
    if (t == 0) {
        std::random_device rd;
        u32 v = 0;
        while (v == 0) v = rd();
        u32 expected = 0;
        t = st.dxva2_token.compare_exchange_strong(expected, v) ? v : expected;
    }
    return t;
}
}  // namespace

GuestAddr mf_dxva2_new_manager_cell(MfPlatManager& mgr, Marshaler& m) {
    auto obj = std::make_shared<MfD3D9DeviceManagerObject>(mgr.runtime(), process_token(mgr));
    return mgr.table().create(m, obj, MfIface::D3D9DeviceManager);
}

u32 mf_dxva2_create_device_manager9(MfPlatManager& mgr, Marshaler& m, GuestAddr token, GuestAddr out) {
    // Recorded "(token, NULL) -> 80004003"; (NULL, NULL) faults on Windows.
    if (token == 0 || out == 0) return kEPointer;
    const u32 t = process_token(mgr);
    const GuestAddr cell = mf_dxva2_new_manager_cell(mgr, m);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return kEOutOfMemory;
    }
    if (m.write_u32(token, t).is_err() || m.write_ptr(out, cell).is_err()) {
        (void)mgr.table().release(m, cell);
        return kEPointer;
    }
    return kSOk;
}

}  // namespace vitreo::winapi::evr
