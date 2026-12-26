// SPDX-License-Identifier: LGPL-2.1-only

/// @file device_notifications.cpp
/// @brief Device, power-setting and suspend/resume notification registrations
///        (RegisterDeviceNotificationW, RegisterPowerSettingNotification,
///        RegisterSuspendResumeNotification and their Unregister counterparts).
///        Split out of the former mixed USER32 stubs file
///        as verbatim code motion.

#include "winapi/user32/user32_ext.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/common/device_change_hub.hpp"
#include "winapi/user32/messages/message_send.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline user32 {

// ---------------------------------------------------------------------------
// Device / power / suspend-resume notification registrations.
//
// Contract: Microsoft Learn RegisterDeviceNotificationW /
// RegisterPowerSettingNotification / RegisterSuspendResumeNotification.
// Measured (s1win_misc_probe "-- notifications"): the recipient window is
// not validated; RegisterDeviceNotification ignores dbch_size and unknown
// flags, rejects a NULL filter (ERROR_INVALID_PARAMETER) and a filter type
// other than a device interface or handle (ERROR_INVALID_DATA), and sets the
// last error to 0 on success; unregistering an unknown handle is
// ERROR_INVALID_HANDLE for device notifications and ERROR_INVALID_PARAMETER
// for power and suspend-resume ones; a flags value that is neither
// DEVICE_NOTIFY_WINDOW_HANDLE nor DEVICE_NOTIFY_SERVICE_HANDLE is
// ERROR_INVALID_PARAMETER.
//
// Device events come from DeviceChangeHub (deliver_device_interface_events
// below). The host raises no power events for a guest.
// ---------------------------------------------------------------------------

namespace {
// dbt.h / winuser.h (Windows SDK 10.0.26100.0).
constexpr u32 WM_DEVICECHANGE = 0x0219;
constexpr u32 DBT_DEVNODES_CHANGED = 0x0007;
constexpr u32 DBT_DEVICEARRIVAL = 0x8000;
constexpr u32 DBT_DEVICEREMOVECOMPLETE = 0x8004;
constexpr u32 DBT_DEVTYP_DEVICEINTERFACE = 5;
constexpr u32 DBT_DEVTYP_HANDLE = 6;
constexpr u32 DEVICE_NOTIFY_SERVICE_HANDLE = 0x00000001;
constexpr u32 DEVICE_NOTIFY_ALL_INTERFACE_CLASSES = 0x00000004;
// DEV_BROADCAST_DEVICEINTERFACE_{A,W}: dbcc_size, dbcc_devicetype,
// dbcc_reserved, dbcc_classguid, then dbcc_name at offset 28.
constexpr usize DBCC_CLASSGUID_OFFSET = 12;
constexpr usize DBCC_NAME_OFFSET = 28;

struct DeviceNotification {
    u64 recipient{};
    u32 flags{};
    u32 device_type{};
    std::array<u8, 16> class_guid{};
    bool ansi{};
};
std::mutex g_device_notify_mutex;
std::unordered_map<u64, DeviceNotification> g_device_notifications;  // by handle
u64 g_next_device_notification = 0x00DE0001ull;

/// The DEV_BROADCAST_DEVICEINTERFACE a recipient receives for @p event, in
/// the character set of the function it registered with.
std::vector<u8> device_interface_broadcast(const DeviceInterfaceEvent& event, bool ansi) {
    const usize unit = ansi ? 1 : 2;
    std::vector<u8> bytes(DBCC_NAME_OFFSET + (event.symbolic_link.size() + 1) * unit, 0);
    const auto put32 = [&](usize at, u32 value) {
        for (usize i = 0; i < 4; ++i) bytes[at + i] = static_cast<u8>(value >> (8 * i));
    };
    put32(0, static_cast<u32>(bytes.size()));
    put32(4, DBT_DEVTYP_DEVICEINTERFACE);
    std::copy(event.class_guid.begin(), event.class_guid.end(),
              bytes.begin() + DBCC_CLASSGUID_OFFSET);
    // Device interface paths are ASCII.
    for (usize i = 0; i < event.symbolic_link.size(); ++i) {
        bytes[DBCC_NAME_OFFSET + i * unit] = static_cast<u8>(event.symbolic_link[i]);
    }
    return bytes;
}
} // namespace

void User32ExtManager::set_device_change_hub(std::shared_ptr<DeviceChangeHub> hub) {
    if (m_device_change_hub) m_device_change_hub->unsubscribe(m_device_change_subscription);
    m_device_change_hub = std::move(hub);
    m_device_change_subscription = 0;
    if (!m_device_change_hub) return;
    m_device_change_subscription = m_device_change_hub->subscribe(
        [this](const std::vector<DeviceInterfaceEvent>& events) {
            deliver_device_interface_events(events);
        });
}

void User32ExtManager::deliver_device_interface_events(
    const std::vector<DeviceInterfaceEvent>& events) {
    // Every delivery is a sent message run by the window's own thread, as a
    // system broadcast is; this (host) thread never waits for a wndproc.
    const auto hub = m_device_change_hub;
    const auto send = [this](windowing::HWND target, std::function<u64()> call) {
        const auto owner = m_hwnd_mgr.owner_thread_id(target);
        if (!owner) return;
        (void)m_queue.notify_thread_send(0, *owner, std::move(call));
    };

    // Learn, RegisterDeviceNotification: a registered window receives
    // DBT_DEVICEARRIVAL / DBT_DEVICEREMOVECOMPLETE with a
    // DEV_BROADCAST_DEVICEINTERFACE for the interface classes it named, or
    // for every class under DEVICE_NOTIFY_ALL_INTERFACE_CLASSES.
    std::vector<DeviceNotification> registrations;
    {
        std::lock_guard lock(g_device_notify_mutex);
        for (const auto& [handle, registration] : g_device_notifications) {
            registrations.push_back(registration);
        }
    }
    for (const auto& event : events) {
        for (const auto& registration : registrations) {
            if (registration.device_type != DBT_DEVTYP_DEVICEINTERFACE) continue;
            if (registration.flags & DEVICE_NOTIFY_SERVICE_HANDLE) continue;
            if (!(registration.flags & DEVICE_NOTIFY_ALL_INTERFACE_CLASSES) &&
                registration.class_guid != event.class_guid) continue;
            const auto target = static_cast<windowing::HWND>(registration.recipient);
            if (!m_hwnd_mgr.is_valid(target) || !m_msgsend_mgr || !hub) continue;
            send(target, [this, hub, target,
                          bytes = device_interface_broadcast(event, registration.ansi),
                          what = event.arrival ? DBT_DEVICEARRIVAL
                                               : DBT_DEVICEREMOVECOMPLETE] {
                // The structure lives only for the duration of the message.
                const GuestAddr block = hub->alloc(bytes.size());
                if (block == 0) return u64{0};
                u64 result = 0;
                if (m_memory.write_bytes(block, bytes.data(), bytes.size()).is_ok()) {
                    result = m_msgsend_mgr->send_message(target, WM_DEVICECHANGE, what, block);
                }
                hub->free(block);
                return result;
            });
        }
    }

    // Learn, WM_DEVICECHANGE / DBT_DEVNODES_CHANGED: "A device has been
    // added to or removed from the system", lParam 0, to every top-level
    // window with no registration.
    for (const windowing::HWND top : m_hwnd_mgr.enum_children(windowing::HWND_DESKTOP)) {
        const windowing::WindowData* data = m_hwnd_mgr.find(top);
        if (m_msgsend_mgr && data && data->wndproc != 0) {
            send(top, [this, top] {
                return m_msgsend_mgr->send_message(top, WM_DEVICECHANGE,
                                                   DBT_DEVNODES_CHANGED, 0);
            });
        } else {
            m_queue.post(windowing::MSG{top, WM_DEVICECHANGE, DBT_DEVNODES_CHANGED, 0, 0, {}});
        }
    }
}

void User32ExtManager::impl_RegisterDeviceNotificationW(Marshaler& m, bool ansi) {
    // HDEVNOTIFY RegisterDeviceNotification(HANDLE, LPVOID filter, DWORD flags)
    const u64 recipient = m.arg(0);
    const GuestAddr filter = m.arg_ptr(1);
    const u32 flags = static_cast<u32>(m.arg(2));
    if (filter == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    const u32 type = m_memory.read_u32(filter + 4).value_or(0xFFFFFFFFu);
    if (type != DBT_DEVTYP_DEVICEINTERFACE && type != DBT_DEVTYP_HANDLE) {
        set_last_error(error_codes::ERROR_INVALID_DATA);
        m.set_return(0u);
        return;
    }
    DeviceNotification registration{recipient, flags, type, {}, ansi};
    if (type == DBT_DEVTYP_DEVICEINTERFACE) {
        (void)m_memory.read_bytes(filter + DBCC_CLASSGUID_OFFSET,
                                  registration.class_guid.data(),
                                  registration.class_guid.size());
    }
    // Registered, but these recipients are not notified yet: a service
    // status handle needs SERVICE_CONTROL_DEVICEEVENT through HandlerEx, and
    // a DBT_DEVTYP_HANDLE filter needs the device behind dbch_handle.
    if ((flags & DEVICE_NOTIFY_SERVICE_HANDLE) != 0) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!RegisterDeviceNotification: "
                                 "DEVICE_NOTIFY_SERVICE_HANDLE recipients get no events\n");
        }
    } else if (type == DBT_DEVTYP_HANDLE) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!RegisterDeviceNotification: "
                                 "DBT_DEVTYP_HANDLE recipients get no events\n");
        }
    }
    u64 handle = 0;
    {
        std::lock_guard lock(g_device_notify_mutex);
        handle = g_next_device_notification++;
        g_device_notifications[handle] = registration;
    }
    set_last_error(0);
    m.set_return(handle);
}

void User32ExtManager::impl_UnregisterDeviceNotification(Marshaler& m) {
    const u64 handle = m.arg(0);
    std::lock_guard lock(g_device_notify_mutex);
    if (g_device_notifications.erase(handle) == 0) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0u);
        return;
    }
    set_last_error(0);
    m.set_return(1u);
}

void User32ExtManager::impl_RegisterPowerSettingNotification(Marshaler& m) {
    const u64 recipient = m.arg(0);
    const GuestAddr guid_ptr = m.arg_ptr(1);
    const u32 flags = static_cast<u32>(m.arg(2));
    constexpr u32 DEVICE_NOTIFY_WINDOW_HANDLE = 0;
    constexpr u32 DEVICE_NOTIFY_SERVICE_HANDLE = 1;

    if (flags != DEVICE_NOTIFY_WINDOW_HANDLE && flags != DEVICE_NOTIFY_SERVICE_HANDLE) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    // Service-status recipients need the SCM's HandlerEx callbacks
    // (SERVICE_CONTROL_POWEREVENT); that mode is not implemented.
    if (flags == DEVICE_NOTIFY_SERVICE_HANDLE) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!RegisterPowerSettingNotification: "
                                 "DEVICE_NOTIFY_SERVICE_HANDLE\n");
        }
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(0);
        return;
    }
    if (guid_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    std::array<u8, 16> setting_guid{};
    if (m.memory().read_bytes(
            guid_ptr, setting_guid.data(), setting_guid.size()).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }

    u64 handle = 0;
    {
        std::lock_guard lock(m_power_setting_mutex);
        handle = m_next_power_setting_handle++;
        m_power_setting_registrations.emplace(
            handle,
            PowerSettingRegistration{recipient, setting_guid, flags});
    }
    VITREO_TRACE(
        "[u32ext] RegisterPowerSettingNotification recipient=0x%llx "
        "flags=%u -> 0x%llx\n",
        static_cast<unsigned long long>(recipient), flags,
        static_cast<unsigned long long>(handle));
    m.set_return(handle);
}

void User32ExtManager::impl_UnregisterPowerSettingNotification(Marshaler& m) {
    const u64 handle = m.arg(0);
    {
        std::lock_guard lock(m_power_setting_mutex);
        if (m_power_setting_registrations.erase(handle) == 0) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
    }

    VITREO_TRACE(
        "[u32ext] UnregisterPowerSettingNotification handle=0x%llx -> TRUE\n",
        static_cast<unsigned long long>(handle));
    m.set_return(1);
}

void User32ExtManager::impl_RegisterSuspendResumeNotification(Marshaler& m) {
    const u64 recipient = m.arg(0);
    const u32 flags = static_cast<u32>(m.arg(1));
    constexpr u32 DEVICE_NOTIFY_WINDOW_HANDLE = 0;
    constexpr u32 DEVICE_NOTIFY_SERVICE_HANDLE = 1;

    if (flags != DEVICE_NOTIFY_WINDOW_HANDLE && flags != DEVICE_NOTIFY_SERVICE_HANDLE) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (flags == DEVICE_NOTIFY_SERVICE_HANDLE) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!RegisterSuspendResumeNotification: "
                                 "DEVICE_NOTIFY_SERVICE_HANDLE\n");
        }
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(0);
        return;
    }

    const u64 handle = m_next_suspend_resume_handle++;
    m_suspend_resume_registrations.emplace(
        handle, SuspendResumeRegistration{recipient, flags});
    VITREO_TRACE("[u32ext] RegisterSuspendResumeNotification recipient=0x%llx flags=%u -> 0x%llx\n",
                 static_cast<unsigned long long>(recipient), flags,
                 static_cast<unsigned long long>(handle));
    m.set_return(handle);
}

void User32ExtManager::impl_UnregisterSuspendResumeNotification(Marshaler& m) {
    const u64 handle = m.arg(0);
    if (m_suspend_resume_registrations.erase(handle) == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    VITREO_TRACE("[u32ext] UnregisterSuspendResumeNotification handle=0x%llx -> TRUE\n",
                 static_cast<unsigned long long>(handle));
    m.set_return(1);
}

} // namespace vitreo::winapi::user32
