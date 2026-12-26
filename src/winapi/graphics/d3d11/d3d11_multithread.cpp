// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d11_multithread.cpp
/// @brief ID3D11Multithread and ID3D10Multithread.
///
/// Enter / Leave on the device's API lock with the per-thread Enter
/// depth, and SetMultithreadProtected / GetMultithreadProtected.
///
/// Split out of d3d11_device_ext.cpp.

#include "winapi/graphics/d3d11/d3d11.hpp"
#include "winapi/graphics/d3d11/d3d11_internal.hpp"
#include "winapi/core/marshaler.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/graphics/common/graphics_locks.hpp"

namespace vitreo::winapi::inline d3d11 {

// -----------------------------------------------------------------------------
// ID3D11Multithread / ID3D10Multithread
// -----------------------------------------------------------------------------

int& d3d11_multithread_enter_depth() {
    thread_local int depth = 0;
    return depth;
}

namespace {

int& multithread_enter_depth() { return d3d11_multithread_enter_depth(); }

}  // namespace

void D3D11Manager::impl_MultithreadMethod(Marshaler& m, usize slot) {
    const GuestAddr self = m.arg_ptr(0);
    InterfaceType type{};
    Device* device = find_device(self, &type);
    if (device == nullptr || (type != InterfaceType::DeviceMultithread &&
                              type != InterfaceType::ContextMultithread)) {
        m.set_return(slot == 1 || slot == 2 ? 0 : d3d11::E_INVALIDARG);
        return;
    }
    switch (slot) {
    case 0:
        // The device's facet QueryInterfaces as the device, the context's as
        // the immediate context, and each counts with its owner (measured).
        m.set_return(query_interface(m, self));
        return;
    case 1:
        m.set_return(add_ref(self));
        return;
    case 2:
        m.set_return(release(self));
        return;
    case 3:
        // Enter: "Enter a device's critical section" (Learn). Measured (a12
        // refmodel [mt]): while one thread is inside Enter another thread's
        // CreateBuffer and IAGetVertexBuffers wait, and its ClearState runs
        // unless protection is on. The split topology holds the device's CS
        // exclusively until the matching Leave; device, child and DXGI
        // methods and context getters take it shared, protected context calls
        // too. The global A/B arm keeps the one lock: the entry holds it,
        // taking it once more keeps it held after the call returns, counted
        // in api_lock_depth so a wait that gives the lock up (a keyed-mutex
        // AcquireSync) gives Enter's hold up too.
        if (graphics_locks::split_locks()) {
            if (device->locks != nullptr) {
                graphics_locks::cs_acquire_exclusive(device->locks->cs);
            }
            // Counted in both topologies: a wait that would give the device
            // lock up (Present's wait for a foreign owner) must keep it
            // while this thread is inside Enter.
            ++multithread_enter_depth();
        } else {
            m_api_mutex.lock();
            ++api_lock_depth();
            ++multithread_enter_depth();
        }
        m.set_return(0);
        return;
    case 4:
        // Leave: a Leave without an Enter on this thread is the
        // application's error (Learn: undefined); it must not release a lock
        // another call of this thread is relying on.
        if (graphics_locks::split_locks()) {
            if (device->locks != nullptr &&
                graphics_locks::cs_release_exclusive(device->locks->cs) &&
                multithread_enter_depth() > 0) {
                --multithread_enter_depth();
            }
        } else if (multithread_enter_depth() > 0) {
            --multithread_enter_depth();
            --api_lock_depth();
            m_api_mutex.unlock();
        }
        m.set_return(0);
        return;
    case 5: {
        // SetMultithreadProtected(BOOL): returns the previous value, and any
        // non-zero BOOL is TRUE (measured: Set(5) then Get reads 1). One flag
        // per device, whichever facet sets it (measured). Stored with release
        // order; calls already running are not drained (concurrent
        // unprotected use was the application's race).
        const bool protect = static_cast<u32>(m.arg(1)) != 0;
        const bool previous =
            device->locks != nullptr &&
            device->locks->multithread_protected.exchange(
                protect, std::memory_order_acq_rel);
        m.set_return(previous ? 1u : 0u);
        return;
    }
    case 6:
        m.set_return(device->multithread_protected() ? 1u : 0u);
        return;
    default:
        unsupported(m, "ID3D11Multithread", slot);
        return;
    }
}

}  // namespace vitreo::winapi::d3d11
