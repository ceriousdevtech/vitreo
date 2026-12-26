// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d11_device_locks.hpp
/// @brief A D3D11 device's locks: its critical section, its immediate
///        context's lane and the protection flag.
#pragma once

#include "winapi/graphics/common/graphics_locks.hpp"

#include <atomic>

namespace vitreo::winapi::inline d3d11 {

class D3D11CsQueue;

/// One per device, never freed (a device record is copied and erased while
/// a stale caller may still name it; devices are few), so a lock a thread
/// holds or waits on is always valid memory.
struct DeviceLocks {
    graphics_locks::DeviceCS cs;
    /// The immediate context's lane: every immediate-context call holds it
    /// (ExecuteCommandList for the whole list), as do Present and the other
    /// DXGI methods of the device's objects (C12).
    graphics_locks::ContextLane immediate;
    /// SetMultithreadProtected's flag (Learn; measured one per device,
    /// default FALSE, TRUE on a D3D10 device). Release-stored, acquire-read
    /// once per entry; toggling does not drain calls already running (C4:
    /// unprotected concurrent use was the application's own race).
    std::atomic<bool> multithread_protected{false};
    /// D3D11_CREATE_DEVICE_SINGLETHREADED (C8): no critical section at all.
    bool single_threaded{false};
    /// The immediate context's CS worker queue (d3d11_cs_thread.cpp), once
    /// a call has been recorded; null after the device is destroyed. Read
    /// by the DXGI entries, which drain it before they run.
    std::atomic<D3D11CsQueue*> cs_queue{nullptr};

    [[nodiscard]] bool is_protected() const noexcept {
        return multithread_protected.load(std::memory_order_acquire);
    }
};

[[nodiscard]] inline DeviceLocks* new_device_locks(bool single_threaded) {
    auto* locks = new DeviceLocks();
    locks->single_threaded = single_threaded;
    return locks;
}

}  // namespace vitreo::winapi::d3d11
