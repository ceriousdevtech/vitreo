// SPDX-License-Identifier: LGPL-2.1-only
/// @file dxgi_adapter.cpp
/// @brief IDXGIAdapter through IDXGIAdapter4 methods (descriptors,
///        video memory, events, CheckInterfaceSupport).
///        Split out of dxgi.cpp as verbatim code motion.
#include "winapi/graphics/dxgi/dxgi.hpp"
#include "winapi/graphics/dxgi/dxgi_internal.hpp"
#include "winapi/core/com_direct.hpp"
#include "winapi/core/guest_com.hpp"

#include "graphics/contracts/backend_device.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/common/virtual_display_modes.hpp"
#include "winapi/graphics/common/adapter_device_presence.hpp"
#include "winapi/graphics/d3d10/d3d10.hpp"
#include "winapi/graphics/common/live_diag.hpp"
#include "vitreo/graphics_iids.hpp"
#include "core/base/graphics_shared_switches.hpp"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <thread>
#include <unistd.h>
#include <utility>

namespace vitreo::winapi::inline dxgi {
namespace {

constexpr u32 DXGI_MEMORY_SEGMENT_GROUP_LOCAL = 0;
constexpr u32 DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL = 1;
constexpr GuidBytes IID_IDXGIDEVICE = guid_to_le_bytes(kIID_IDXGIDevice);
/// d3d10.h / d3d10_1.h (tools/audit_guid_constants.py checks both).
constexpr GuidBytes IID_ID3D10DEVICE{
    0x0F, 0x4C, 0x7E, 0x9B, 0x2C, 0x34, 0x06, 0x41,
    0xA1, 0x9F, 0x4F, 0x27, 0x04, 0xF6, 0x89, 0xF0};
constexpr GuidBytes IID_ID3D10DEVICE1{
    0x8F, 0x4C, 0x7E, 0x9B, 0x2C, 0x34, 0x06, 0x41,
    0xA1, 0x9F, 0x4F, 0x27, 0x04, 0xF6, 0x89, 0xF0};

/// User-mode driver version reported by IDXGIAdapter::CheckInterfaceSupport,
/// as the four 16-bit components of a LARGE_INTEGER.
///
/// This used to be 1.0.0.0 ("Vitreo's own contract version"). That is not a
/// neutral value: guests do not read it as "which Vitreo", they read it as a
/// DRIVER version and compare it against thresholds, so 1.0.0.0 sorts older
/// than every threshold that exists and pushes every such guest onto its
/// oldest-driver fallback path. Callers read 1.0.0.0 as the user-mode driver
/// version and compare it with blocklist entries of the form "vendor X,
/// driver version < Y -> block", so 1.0.0.0 matches all of them.
///
/// The default here sorts as current. It is a statement about capability, not
/// a claim to be someone else's driver: the vendor ID stays truthfully Apple.
/// The per-capsule knob is the display-class registry `DriverVersion` value;
/// VITREO_DXGI_DRIVER_VERSION="a.b.c.d" is the per-run override above it.
[[nodiscard]] u64 dxgi_umd_driver_version() {
    namespace identity = display_device_identity;
    if (const char* spec = switches::graphics_shared::dxgi_driver_version.read_now()) {
        if (const auto parsed = identity::parse_driver_version(spec)) {
            return *parsed;
        }
    }
    return identity::adapter_identity().driver_version.value_or(
        identity::DEFAULT_DRIVER_VERSION);
}

} // namespace

bool DxgiManager::write_adapter_desc(Marshaler& m, GuestAddr address,
                                     u32 version) const {
    if (address == 0) return false;
    const usize pointer_size = m_is_64bit ? 8 : 4;
    // version 0: DXGI_ADAPTER_DESC, 1: +Flags, 2: +preemption fields
    const usize size = 272 + 3 * pointer_size + 8 +
        (version == 0 ? 0u : (version == 1 ? 4u : 12u));
    std::vector<u8> bytes(size, 0);
    if (m_memory.write_bytes(address, bytes.data(), bytes.size()).is_err()) {
        return false;
    }

    const usize description_length =
        std::min<usize>(m_adapter_info.description.size(), 127);
    for (usize index = 0; index < description_length; ++index) {
        const u16 character =
            static_cast<u8>(m_adapter_info.description[index]);
        if (m_memory.write_u16(address + index * sizeof(u16),
                               character).is_err()) {
            return false;
        }
    }
    if (m.write_u32(address + 256, m_adapter_info.vendor_id).is_err() ||
        m.write_u32(address + 260, m_adapter_info.device_id).is_err() ||
        m.write_u32(address + 264, m_adapter_info.subsystem_id).is_err() ||
        m.write_u32(address + 268, m_adapter_info.revision).is_err()) {
        return false;
    }

    GuestAddr offset = address + 272;
    const auto write_size_t = [&](u64 value) {
        const bool ok = m_is_64bit
            ? m_memory.write_u64(offset, value).is_ok()
            : m_memory.write_u32(offset, static_cast<u32>(
                  std::min<u64>(value, 0xFFFFFFFFull))).is_ok();
        offset += pointer_size;
        return ok;
    };
    if (!write_size_t(m_adapter_info.dedicated_video_memory) ||
        !write_size_t(m_adapter_info.dedicated_system_memory) ||
        !write_size_t(m_adapter_info.shared_system_memory)) {
        return false;
    }
    // Stable process-local LUID for the one adapter.
    if (m.write_u32(offset, ADAPTER_LUID_LOW).is_err() ||
        m.write_u32(offset + 4, ADAPTER_LUID_HIGH).is_err()) {
        return false;
    }
    offset += 8;
    if (version == 0) return true;
    if (m.write_u32(offset, 0).is_err()) return false; // Flags
    offset += 4;
    if (version == 1) return true;
    constexpr u32 DXGI_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY = 0;
    constexpr u32 DXGI_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY = 0;
    return m.write_u32(offset,
                       DXGI_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY).is_ok() &&
           m.write_u32(offset + 4,
                       DXGI_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY).is_ok();
}

void DxgiManager::log_adapter_desc(const char* api, u32 version) const {
    if (!live_diag::caps_log_enabled()) return;
    live_diag::caps::AdapterDesc desc;
    desc.api = api;
    desc.description = m_adapter_info.description;
    desc.vendor_id = m_adapter_info.vendor_id;
    desc.device_id = m_adapter_info.device_id;
    desc.subsystem_id = m_adapter_info.subsystem_id;
    desc.revision = m_adapter_info.revision;
    desc.dedicated_video_memory = m_adapter_info.dedicated_video_memory;
    desc.dedicated_system_memory = m_adapter_info.dedicated_system_memory;
    desc.shared_system_memory = m_adapter_info.shared_system_memory;
    desc.luid_low = ADAPTER_LUID_LOW;
    desc.luid_high = static_cast<i32>(ADAPTER_LUID_HIGH);
    // write_adapter_desc: version 1 adds Flags (0), version 2 the two
    // preemption granularities (DMA_BUFFER_BOUNDARY, 0).
    desc.has_flags = version >= 1;
    desc.has_preemption = version >= 2;
    live_diag::caps::log(live_diag::caps::format_adapter_desc(desc));
}

void DxgiManager::impl_GetDesc(Marshaler& m) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr description = m.arg_ptr(1);
    const auto object = m_objects.find(self);
    if (object == m_objects.end() ||
        object->second.type != ObjectType::Adapter ||
        !write_adapter_desc(m, description, 0)) {
        m.set_return(dxgi::E_INVALIDARG);
        return;
    }
    VITREO_TRACE("[dxgi] IDXGIAdapter::GetDesc -> \"%s\"\n",
                 m_adapter_info.description.c_str());
    log_adapter_desc("IDXGIAdapter::GetDesc", 0);
    dxgi_diag("IDXGIAdapter::GetDesc -> \"%s\"",
              m_adapter_info.description.c_str());
    m.set_return(dxgi::S_OK);
}

void DxgiManager::impl_GetDesc1(Marshaler& m) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr description = m.arg_ptr(1);
    const auto object = m_objects.find(self);
    if (object == m_objects.end() ||
        object->second.type != ObjectType::Adapter ||
        !write_adapter_desc(m, description, 1)) {
        m.set_return(dxgi::E_INVALIDARG);
        return;
    }
    VITREO_TRACE("[dxgi] IDXGIAdapter1::GetDesc1 -> \"%s\"\n",
                 m_adapter_info.description.c_str());
    log_adapter_desc("IDXGIAdapter1::GetDesc1", 1);
    dxgi_diag("IDXGIAdapter1::GetDesc1 -> \"%s\"",
              m_adapter_info.description.c_str());
    m.set_return(dxgi::S_OK);
}

void DxgiManager::impl_GetDesc2(Marshaler& m) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr description = m.arg_ptr(1);
    const auto object = m_objects.find(self);
    if (object == m_objects.end() ||
        object->second.type != ObjectType::Adapter ||
        !write_adapter_desc(m, description, 2)) {
        m.set_return(dxgi::E_INVALIDARG);
        return;
    }
    log_adapter_desc("IDXGIAdapter2::GetDesc2", 2);
    dxgi_diag("IDXGIAdapter2::GetDesc2 -> \"%s\"",
              m_adapter_info.description.c_str());
    m.set_return(dxgi::S_OK);
}

bool DxgiManager::adapter_object(GuestAddr self) const {
    const auto object = m_objects.find(self);
    return object != m_objects.end() && object->second.type == ObjectType::Adapter;
}

::vitreo::graphics::BackendVideoMemoryInfo DxgiManager::video_memory_info(u32 segment) const {
    if (segment != DXGI_MEMORY_SEGMENT_GROUP_LOCAL) return {};
    ::vitreo::graphics::BackendVideoMemoryInfo live{};
    const auto* device = m_adapter_info_is_explicit
        ? nullptr : ::vitreo::graphics::active_backend_device();
    if (device != nullptr && device->query_video_memory(live)) {
        // The backend budget is bounded by the working set; the dedicated
        // pool reported in the descriptor may be smaller (half the RAM), and
        // Budget never exceeds DedicatedVideoMemory.
        live.budget = std::min(live.budget, m_adapter_info.dedicated_video_memory);
        return live;
    }
    return {m_adapter_info.dedicated_video_memory, 0};
}

u32 DxgiManager::register_adapter3_event(Marshaler& m,
                                         std::unordered_set<u32>& cookies,
                                         u32& next_cookie) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr event = m.arg_ptr(1);
    const GuestAddr cookie_out = m.arg_ptr(2);
    // Windows: a null event or null cookie pointer returns
    // DXGI_ERROR_INVALID_CALL and leaves *pdwCookie untouched.
    if (!adapter_object(self) || event == 0 || cookie_out == 0) {
        return dxgi::ERROR_INVALID_CALL;
    }
    const u32 cookie = next_cookie++;
    if (m.write_u32(cookie_out, cookie).is_err()) {
        --next_cookie;
        return dxgi::E_INVALIDARG;
    }
    cookies.insert(cookie);
    return dxgi::S_OK;
}

void DxgiManager::impl_RegisterHardwareContentProtectionTeardownStatusEvent(
    Marshaler& m) {
    const u32 hr = register_adapter3_event(m, m_hwcp_teardown_cookies,
                                           m_next_hwcp_teardown_cookie);
    if (hr == dxgi::S_OK) {
        dxgi_diag("RegisterHardwareContentProtectionTeardownStatusEvent -> "
                  "cookie issued (this host never tears HWCP down)");
    }
    m.set_return(hr);
}

void DxgiManager::impl_UnregisterHardwareContentProtectionTeardownStatus(
    Marshaler& m) {
    // Learn: void UnregisterHardwareContentProtectionTeardownStatus(DWORD).
    const GuestAddr self = m.arg_ptr(0);
    const u32 cookie = static_cast<u32>(m.arg(1));
    if (adapter_object(self)) {
        m_hwcp_teardown_cookies.erase(cookie);
    }
    m.set_return(0);
}

void DxgiManager::impl_QueryVideoMemoryInfo(Marshaler& m) {
    const GuestAddr self = m.arg_ptr(0);
    const u32 node = static_cast<u32>(m.arg(1));
    const u32 segment = static_cast<u32>(m.arg(2));
    const GuestAddr info_out = m.arg_ptr(3);
    if (!adapter_object(self) || info_out == 0) {
        m.set_return(dxgi::E_INVALIDARG);
        return;
    }
    if (node != 0 ||
        (segment != DXGI_MEMORY_SEGMENT_GROUP_LOCAL &&
         segment != DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL)) {
        m.set_return(dxgi::E_INVALIDARG);
        return;
    }
    // Discrete-class profile (detect_adapter_info): LOCAL is the dedicated
    // pool, DXGI_ADAPTER_DESC::DedicatedVideoMemory, and every GPU resource
    // lives in it; NON_LOCAL, the system-memory pool behind
    // SharedSystemMemory (0), is all zeros -- the layout Windows measures
    // too. The live budget is what GPU admission would still grant, never
    // more than the working set reported as dedicated.
    const auto [budget, usage] = video_memory_info(segment);
    // AvailableForReservation is not derivable from Windows beyond
    // <= Budget; it keeps half the budget (the RTX 4080 SUPER reports about
    // 51%, dxgi_reservation_probe).
    const u64 available = budget / 2;
    // DXGI_QUERY_VIDEO_MEMORY_INFO is four UINT64s on both bitnesses
    // (dxgi1_4.h). CurrentReservation is the last accepted
    // SetVideoMemoryReservation for the segment.
    const u64 reservation =
        m_video_memory_reservation[segment].load(std::memory_order_acquire);
    if (m_memory.write_u64(info_out, budget).is_err() ||
        m_memory.write_u64(info_out + 8, usage).is_err() ||
        m_memory.write_u64(info_out + 16, available).is_err() ||
        m_memory.write_u64(info_out + 24, reservation).is_err()) {
        m.set_return(dxgi::E_INVALIDARG);
        return;
    }
    dxgi_diag("QueryVideoMemoryInfo node=%u seg=%u budget=%llu usage=%llu",
              node, segment, static_cast<unsigned long long>(budget),
              static_cast<unsigned long long>(usage));
    m.set_return(dxgi::S_OK);
}

void DxgiManager::impl_SetVideoMemoryReservation(Marshaler& m) {
    const GuestAddr self = m.arg_ptr(0);
    const u32 node = static_cast<u32>(m.arg(1));
    const u32 segment = static_cast<u32>(m.arg(2));
    u64 reservation = m.arg(3);
    if (!m_is_64bit) {
        reservation |= m.arg(4) << 32;
    }
    // Measured on an NVIDIA RTX 4080 SUPER, x64 and x86
    // (tools/oracle_probe/dxgi_reservation_probe.c), both segment groups:
    //  - until a D3D11 or D3D12 device has been created on the adapter,
    //    every reservation, 0 included, is E_INVALIDARG (a UMA adapter with
    //    no device measures the same, dxgi_adapter3_probe);
    //  - after that, even once the device is released, any amount from 0 to
    //    QueryVideoMemoryInfo's AvailableForReservation succeeds and becomes
    //    CurrentReservation exactly; one byte more is E_INVALIDARG and
    //    leaves the previous reservation in place; 0 clears it.
    if (!adapter_object(self) || node != 0 ||
        (segment != DXGI_MEMORY_SEGMENT_GROUP_LOCAL &&
         segment != DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL)) {
        m.set_return(dxgi::E_INVALIDARG);
        return;
    }
    if (!graphics_common::adapter_has_had_device()) {
        m.set_return(dxgi::E_INVALIDARG);
        return;
    }
    // The same AvailableForReservation QueryVideoMemoryInfo reports.
    const u64 budget = video_memory_info(segment).budget;
    if (reservation > budget / 2) {
        m.set_return(dxgi::E_INVALIDARG);
        return;
    }
    m_video_memory_reservation[segment].store(reservation,
                                              std::memory_order_release);
    dxgi_diag("SetVideoMemoryReservation seg=%u bytes=%llu -> S_OK", segment,
              static_cast<unsigned long long>(reservation));
    m.set_return(dxgi::S_OK);
}

void DxgiManager::impl_RegisterVideoMemoryBudgetChangeNotificationEvent(
    Marshaler& m) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr event_handle = m.arg_ptr(1);
    const GuestAddr cookie_out = m.arg_ptr(2);
    m.set_return(dxgi::ERROR_INVALID_CALL);
    if (!adapter_object(self) || event_handle == 0 || cookie_out == 0) return;
    if (m_sync_manager == nullptr ||
        event_handle != static_cast<Handle>(event_handle)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return;
    }
    auto owner = m_budget_notifications.find(self);
    if (owner != m_budget_notifications.end() &&
        std::any_of(owner->second.begin(), owner->second.end(),
            [event_handle](const auto& pair) {
                return pair.second.handle == event_handle;
            })) return;

    u32 error = 0;
    auto event = m_sync_manager->reference_event_for_signal(
        static_cast<Handle>(event_handle), error);
    if (!event) {
        set_last_error(error);
        return;
    }
    u32 cookie = 1;
    if (owner != m_budget_notifications.end()) {
        while (owner->second.contains(cookie)) ++cookie;
    }
    if (!m_memory.is_range_writable(cookie_out, sizeof(cookie), m_is_64bit)) {
        m.set_return(dxgi::E_INVALIDARG);
        return;
    }
    if (!m_budget_worker_started) {
        if (pthread_create(&m_budget_worker, nullptr, [](void* context) -> void* {
                static_cast<DxgiManager*>(context)->watch_video_memory_budget();
                return nullptr;
            }, this) != 0) {
            m.set_return(dxgi::E_OUTOFMEMORY);
            return;
        }
        m_budget_worker_started = true;
    }
    // Registration publishes the current budget with an initial event, even
    // with no D3D device and no budget change (dxgi_budget_event_probe).
    if (m_budget_notifications.empty()) {
        m_last_notified_budget =
            video_memory_info(DXGI_MEMORY_SEGMENT_GROUP_LOCAL).budget;
    }
    if (m.write_u32(cookie_out, cookie).is_err()) {
        m.set_return(dxgi::E_INVALIDARG);
        return;
    }
    m_budget_notifications[self].emplace(
        cookie, BudgetNotification{event_handle, std::move(event)});
    auto& registered = m_budget_notifications.at(self).at(cookie);
    (void)registered.event->signal_for_io();
    m_budget_cv.notify_one();
    dxgi_diag("RegisterVideoMemoryBudgetChangeNotificationEvent -> cookie %u",
              cookie);
    m.set_return(dxgi::S_OK);
}

void DxgiManager::watch_video_memory_budget() {
    // The backend does not publish budget changes. Poll the same value
    // exposed by QueryVideoMemoryInfo only while listeners exist, including
    // when every guest thread is blocked on one of their events.
    std::unique_lock lock(m_api_mutex);
    while (!m_budget_worker_stopping) {
        m_budget_cv.wait(lock, [this] {
            return m_budget_worker_stopping || !m_budget_notifications.empty();
        });
        if (m_budget_worker_stopping) break;
        m_budget_cv.wait_for(lock, std::chrono::milliseconds(100), [this] {
            return m_budget_worker_stopping || m_budget_notifications.empty();
        });
        if (m_budget_worker_stopping || m_budget_notifications.empty()) continue;
        ::vitreo::graphics::AutoreleaseScope pool;
        const u64 budget = video_memory_info(DXGI_MEMORY_SEGMENT_GROUP_LOCAL).budget;
        if (budget == m_last_notified_budget) continue;
        m_last_notified_budget = budget;
        for (const auto& [adapter, notifications] : m_budget_notifications) {
            for (const auto& [cookie, notification] : notifications) {
                (void)notification.event->signal_for_io();
            }
        }
    }
}

void DxgiManager::impl_UnregisterVideoMemoryBudgetChangeNotification(
    Marshaler& m) {
    // Learn: void UnregisterVideoMemoryBudgetChangeNotification(DWORD).
    const GuestAddr self = m.arg_ptr(0);
    const u32 cookie = static_cast<u32>(m.arg(1));
    auto owner = m_budget_notifications.find(self);
    if (owner != m_budget_notifications.end()) {
        owner->second.erase(cookie);
        if (owner->second.empty()) {
            m_budget_notifications.erase(owner);
            m_budget_cv.notify_one();
        }
    }
    m.set_return(0);
}

void DxgiManager::impl_GetDesc3(Marshaler& m) {
    // DXGI_ADAPTER_DESC3 is DXGI_ADAPTER_DESC2 with Flags typed as
    // DXGI_ADAPTER_FLAG3. FLAG3_NONE is 0; this host is not remote, not
    // software, and does not advertise ACG or fence extras.
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr description = m.arg_ptr(1);
    if (!adapter_object(self) || !write_adapter_desc(m, description, 2)) {
        m.set_return(dxgi::E_INVALIDARG);
        return;
    }
    log_adapter_desc("IDXGIAdapter4::GetDesc3", 2);
    dxgi_diag("IDXGIAdapter4::GetDesc3 -> \"%s\"",
              m_adapter_info.description.c_str());
    m.set_return(dxgi::S_OK);
}

void DxgiManager::impl_CheckInterfaceSupport(Marshaler& m) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr iid_address = m.arg_ptr(1);
    const GuestAddr version_out = m.arg_ptr(2);
    // An unsupported interface leaves *pUMDVersion untouched (measured).
    const auto adapter = m_objects.find(self);
    if (adapter == m_objects.end() ||
        adapter->second.type != ObjectType::Adapter) {
        m.set_return(dxgi::ERROR_INVALID_CALL);
        return;
    }
    GuidBytes iid{};
    if (!read_guid(iid_address, iid)) {
        m.set_return(dxgi::ERROR_INVALID_CALL);
        return;
    }
    // Learn CheckInterfaceSupport: IDXGIDevice and the Direct3D 10 device
    // interfaces are answerable (the page's own example asks for
    // ID3D10Device). D3D10 devices exist only while the D3D10 frontend is
    // enabled; otherwise the adapter supports no D3D10 device.
    const bool d3d10_device =
        (guid_equal(iid, IID_ID3D10DEVICE) ||
         guid_equal(iid, IID_ID3D10DEVICE1)) &&
        d3d10::d3d10_enabled();
    if (guid_equal(iid, IID_IDXGIDEVICE) || d3d10_device) {
        const u64 driver_version = dxgi_umd_driver_version();
        if (version_out != 0 &&
            m_memory.write_u64(version_out, driver_version).is_err()) {
            m.set_return(dxgi::ERROR_INVALID_CALL);
            return;
        }
        dxgi_diag(
            "IDXGIAdapter::CheckInterfaceSupport "
            "iid=54ec77fa-1377-44e6-8c32-88fd5f44c84c -> S_OK");
        m.set_return(dxgi::S_OK);
        return;
    }
    // Windows documents DXGI_ERROR_UNSUPPORTED for unsupported interfaces,
    // including every Direct3D 11.x-or-newer interface. E_NOINTERFACE is not
    // the contract of this DXGI method.
    dxgi_diag(
        "IDXGIAdapter::CheckInterfaceSupport "
        "iid=%02x%02x%02x%02x-%02x%02x-%02x%02x-"
        "%02x%02x-%02x%02x%02x%02x%02x%02x -> "
        "DXGI_ERROR_UNSUPPORTED",
        iid[3], iid[2], iid[1], iid[0], iid[5], iid[4], iid[7], iid[6],
        iid[8], iid[9], iid[10], iid[11], iid[12], iid[13], iid[14], iid[15]);
    m.set_return(dxgi::ERROR_UNSUPPORTED);
}

} // namespace vitreo::winapi::dxgi
