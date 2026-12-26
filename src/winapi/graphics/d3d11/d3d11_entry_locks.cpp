// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d11_entry_locks.cpp
/// @brief D3D11Manager::EntryLocks: which locks one guest entry takes, after
///        the Enter matrix measured on Windows.
///
/// Sources:
///  - C1-C3 (Learn, D3D11.3 §6.2): device methods are free-threaded and
///    re-entrant; they share the device's critical section only to wait
///    for an Enter (measured: CreateBuffer waits under an unprotected Enter).
///  - C4 / L1 (Learn): a context is single-threaded; two contexts
///    run concurrently. L7 (Learn ID3D11Multithread::Enter) lists device,
///    DXGI, resource, view, shader, state and asynchronous interfaces --
///    not contexts. Measured (a12 refmodel [mt]): with protection off,
///    ClearState runs during another thread's Enter and IAGetVertexBuffers
///    waits; with protection on, all three wait.
///  - C9-C11: protected (and every D3D10) device: each call is atomic.
///  - C12: DXGI methods do not run concurrently with the immediate
///    context; Present belongs to its thread. A DXGI method therefore
///    holds the immediate context's lane, and only AddRef / Release /
///    QueryInterface are free.
///  - C13: AddRef/Release/QueryInterface take no device lock.

#include "winapi/graphics/d3d11/d3d11.hpp"

#include "winapi/graphics/common/device_lock_profile.hpp"
#include "winapi/graphics/common/graphics_locks.hpp"
#include "winapi/graphics/dxgi/dxgi.hpp"

#include <atomic>

namespace vitreo::winapi::inline d3d11 {

namespace {

/// ID3D11DeviceContext(1-4) slots that read state back -- the measured
/// "IAGetVertexBuffers waited" class -- and the ID3D11DeviceChild methods
/// (GetDevice, Get/SetPrivateData, SetPrivateDataInterface), which are
/// child-interface methods (C9).
[[nodiscard]] constexpr bool context_slot_waits_unprotected(u32 slot) {
    return (slot >= 3 && slot <= 6) ||      // ID3D11DeviceChild
           slot == 56 ||                    // GetResourceMinLOD
           (slot >= 72 && slot <= 109) ||   // the *Get* family
           slot == 112 || slot == 113 ||    // GetType, GetContextFlags
           (slot >= 125 && slot <= 130) ||  // *GetConstantBuffers1
           slot == 148;                     // GetHardwareProtectionState
}

std::atomic<D3D11Manager::EntryLocks::Hook> g_entry_hook{nullptr};
std::atomic<void*> g_entry_hook_context{nullptr};

}  // namespace

void D3D11Manager::EntryLocks::set_hook_for_test(Hook hook,
                                                 void* context) noexcept {
    g_entry_hook_context.store(context, std::memory_order_relaxed);
    g_entry_hook.store(hook, std::memory_order_release);
}

D3D11Manager::EntryTarget D3D11Manager::entry_target(EntryClass klass,
                                                     GuestAddr self) {
    EntryTarget out;
    if (self == 0) return out;
    const auto locks_of = [this](GuestAddr owner) -> d3d11::DeviceLocks* {
        if (owner == 0) return nullptr;
        const auto device = m_devices.find(owner);
        return device != m_devices.end() ? device->second.locks : nullptr;
    };
    switch (klass) {
    case EntryClass::Context: {
        InterfaceType type{};
        Device* device = find_device(self, &type);
        if (device == nullptr) return out;
        out.locks = device->locks;
        const GuestAddr context = type == InterfaceType::Annotation
                                      ? deferred_context_of(self)
                                      : self;
        if (context != 0 && context != device->context_interface) {
            if (DeferredContext* deferred =
                    m_deferred_contexts.find_live(context)) {
                out.deferred = true;
                out.lane = deferred->lane;
                return out;
            }
        }
        out.lane = out.locks != nullptr ? &out.locks->immediate : nullptr;
        return out;
    }
    case EntryClass::Device:
    case EntryClass::DxgiDevice:
    case EntryClass::Multithread: {
        Device* device = find_device(self);
        if (device != nullptr) out.locks = device->locks;
        return out;
    }
    case EntryClass::SwapChain: {
        if (const SwapChain* chain = m_swap_chains.find_live(self)) {
            out.locks = locks_of(chain->device_owner);
        }
        return out;
    }
    case EntryClass::D3D10:
        if (Device* device = find_device(self)) {
            out.locks = device->locks;
            return out;
        }
        [[fallthrough]];
    case EntryClass::Child:
    case EntryClass::DxgiChild: {
        // The object whose 64-byte slot holds this facet (the interface
        // itself, its DXGI facets at +0x20/+0x28/+0x30, its D3D10 facet at
        // +0x38).
        const d3d11::ObjectTable::Slot* slot = m_object_table.find_slot(self);
        if (slot == nullptr) return out;
        const GuestAddr key = slot->key.load(std::memory_order_acquire);
        if (key == 0 || self < key || self - key >= 0x40) return out;
        GuestAddr owner = 0;
        switch (m_object_table.kind_of(key)) {
        case d3d11::ObjectKind::SwapChain:
            if (const SwapChain* chain = m_swap_chains.find_live(key)) {
                owner = chain->device_owner;
            }
            break;
        case d3d11::ObjectKind::SubresourceSurface:
            if (const auto* surface = m_subresource_surfaces.find_live(key)) {
                if (const Texture2D* texture =
                        m_textures.find_live(surface->texture)) {
                    owner = texture->device_owner;
                }
            }
            break;
        case d3d11::ObjectKind::DeferredContext:
            if (const DeferredContext* deferred =
                    m_deferred_contexts.find_live(key)) {
                owner = deferred->device_owner;
            }
            break;
        default:
            owner = device_owner_of(key);
            break;
        }
        out.locks = locks_of(owner);
        return out;
    }
    case EntryClass::Export:
        return out;
    }
    return out;
}

D3D11Manager::EntryLocks::EntryLocks(D3D11Manager& manager, EntryClass klass,
                                     u32 slot, GuestAddr self,
                                     const char* iface) noexcept
    : m_manager(manager), m_iface(iface), m_slot(slot) {
    // No record this entry can still name is recycled while
    // it runs, whatever it looks up lock-free.
    manager.m_object_table.pin();
    m_outer = graphics_locks::thread_entry_depth()++ == 0;

    bool want_cs = false;
    bool want_lane = false;
    EntryTarget target;
    const bool iunknown = slot <= 2 && klass != EntryClass::Export;
    if (iunknown) {
        // C13: QueryInterface, AddRef and Release take no device lock. A
        // DXGI interface's final Release destroys DXGI-side state (a swap
        // chain's backend, a surface's mapping): that one takes the DXGI
        // lock, never the device's.
        m_dxgi = (slot == 2 && (klass == EntryClass::SwapChain ||
                                klass == EntryClass::DxgiChild ||
                                klass == EntryClass::DxgiDevice)) ||
                 // The D3D10 layer's tables (blobs, state blocks) are under
                 // the DXGI lock for every call, its IUnknown included.
                 klass == EntryClass::D3D10;
    } else {
        target = manager.entry_target(klass, self);
        d3d11::DeviceLocks* const locks = target.locks;
        const bool threaded = locks != nullptr && !locks->single_threaded;
        switch (klass) {
        case EntryClass::Context: {
            if (locks == nullptr) break;
            const bool protect = locks->is_protected();
            want_cs = threaded &&
                      (protect || context_slot_waits_unprotected(slot));
            want_lane = !target.deferred || (threaded && protect);
            break;
        }
        case EntryClass::Device:
        case EntryClass::Child:
            want_cs = threaded;
            break;
        case EntryClass::DxgiDevice:
        case EntryClass::DxgiChild:
        case EntryClass::SwapChain:
        case EntryClass::D3D10:
            want_cs = threaded;
            want_lane = locks != nullptr;
            if (locks != nullptr) target.lane = &locks->immediate;
            // The D3D10 layer's own tables (blobs, state blocks, per-thread
            // scratch) stay under the one DXGI lock, as the whole layer did.
            m_dxgi = true;
            break;
        case EntryClass::Multithread:
            // Enter / Leave take and drop the CS themselves (slots 3, 4);
            // Set/GetMultithreadProtected wait for an Enter (D1-0: an
            // unmeasured class takes the conservative path).
            want_cs = threaded && slot >= 5;
            break;
        case EntryClass::Export:
            // D3D11CreateDevice*, the d3d10.dll functions: rare, and they
            // reach DXGI (adapters, a swap chain); the DXGI lock covers them.
            m_dxgi = true;
            break;
        }
    }
    if (want_cs) {
        m_cs = &target.locks->cs;
        graphics_locks::cs_acquire_shared(*m_cs);
    }
    if (want_lane && target.lane != nullptr) {
        m_lane = target.lane;
        graphics_locks::lane_acquire(*m_lane);
    }
    if (m_dxgi) {
        std::recursive_mutex& mutex = manager.m_dxgi.api_mutex();
        device_lock_profile::lock(mutex);
        graphics_locks::rank_acquired(graphics_locks::Rank::Dxgi);
        ++manager.api_lock_depth();
    }
    // C12: a DXGI method does not run concurrently with the immediate
    // context, so it sees every call recorded for the CS worker done
    // (d3d11_cs_thread.cpp). It holds the immediate lane now, which the
    // context's own entries take too, so nothing records meanwhile.
    if (m_lane != nullptr && target.locks != nullptr &&
        m_lane == &target.locks->immediate &&
        (klass == EntryClass::DxgiDevice || klass == EntryClass::DxgiChild ||
         klass == EntryClass::SwapChain || klass == EntryClass::D3D10)) {
        manager.cs_drain(target.locks);
    }
    if (m_outer) {
        device_lock_profile::begin_hold(
            /*lockless=*/m_cs == nullptr && m_lane == nullptr && !m_dxgi);
    }
    if (Hook hook = g_entry_hook.load(std::memory_order_acquire))
        [[unlikely]] {
        hook(g_entry_hook_context.load(std::memory_order_relaxed), klass,
             slot, self);
    }
}

D3D11Manager::EntryLocks::~EntryLocks() {
    if (m_outer) device_lock_profile::end_hold(m_iface, m_slot);
    if (m_dxgi) {
        --m_manager.api_lock_depth();
        graphics_locks::rank_released(graphics_locks::Rank::Dxgi);
        m_manager.m_dxgi.api_mutex().unlock();
    }
    if (m_lane != nullptr) graphics_locks::lane_release(*m_lane);
    if (m_cs != nullptr) graphics_locks::cs_release_shared(*m_cs);
    --graphics_locks::thread_entry_depth();
    m_manager.m_object_table.unpin();
}

}  // namespace vitreo::winapi::d3d11
