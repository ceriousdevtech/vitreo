// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file device_change_hub.hpp
/// @brief The process's Plug and Play event source: device interface
///        arrivals and removals, fanned out to the Windows notification
///        contracts (WM_DEVICECHANGE, RegisterDeviceNotification,
///        CM_Register_Notification).
///
/// The only hot-pluggable devices Vitreo models are the host game
/// controllers of GamepadHidCatalog. The hub compares the catalog's census
/// against the previous one each time the host reports a connection change
/// and hands the difference to its subscribers on its own worker thread.
/// No subscriber is told about interfaces that exist when the hub starts
/// (Learn, CM_Register_Notification: "does not provide notification of
/// existing device interfaces").

#include "winapi/common/gamepad_hid_catalog.hpp"

#include <array>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace vitreo::winapi {

struct DeviceInterfaceEvent {
    bool arrival{};
    std::array<u8, 16> class_guid{};   ///< Device interface class, GUID memory layout.
    std::string symbolic_link;         ///< `\\?\...#{class}` device interface path.
    std::string instance_id;           ///< Device instance that exposes it.
};

class DeviceChangeHub {
public:
    using Listener = std::function<void(const std::vector<DeviceInterfaceEvent>&)>;
    /// Guest-side services the notification contracts need. `launch` starts
    /// `callback(a0..a4)` on a new guest thread and returns its thread id
    /// (0: not started); the runtime reports that thread's exit through
    /// on_thread_exit. `alloc`/`free` are the process heap.
    struct GuestServices {
        std::function<u32(GuestAddr callback, const std::array<u64, 5>& args)> launch;
        std::function<GuestAddr(usize bytes)> alloc;
        std::function<void(GuestAddr block)> free;
    };

    explicit DeviceChangeHub(std::shared_ptr<GamepadHidCatalog> gamepads)
        : m_gamepads(std::move(gamepads)) {}
    ~DeviceChangeHub() { stop(); }
    DeviceChangeHub(const DeviceChangeHub&) = delete;
    DeviceChangeHub& operator=(const DeviceChangeHub&) = delete;

    void set_guest_services(GuestServices services) {
        std::lock_guard lock(m_mutex);
        m_services = std::move(services);
    }

    /// GUID_DEVINTERFACE_HID in memory layout (generated from hidclass.h).
    [[nodiscard]] static std::array<u8, 16> hid_interface_class() {
        std::array<u8, 16> guid{};
        gamepad_hid::store32(guid, 0, hid_sdk::kGUID_DEVINTERFACE_HID_Data1);
        gamepad_hid::store16(guid, 4, hid_sdk::kGUID_DEVINTERFACE_HID_Data2);
        gamepad_hid::store16(guid, 6, hid_sdk::kGUID_DEVINTERFACE_HID_Data3);
        const u32 tail[] = {
            hid_sdk::kGUID_DEVINTERFACE_HID_Data4_0, hid_sdk::kGUID_DEVINTERFACE_HID_Data4_1,
            hid_sdk::kGUID_DEVINTERFACE_HID_Data4_2, hid_sdk::kGUID_DEVINTERFACE_HID_Data4_3,
            hid_sdk::kGUID_DEVINTERFACE_HID_Data4_4, hid_sdk::kGUID_DEVINTERFACE_HID_Data4_5,
            hid_sdk::kGUID_DEVINTERFACE_HID_Data4_6, hid_sdk::kGUID_DEVINTERFACE_HID_Data4_7};
        for (usize i = 0; i < 8; ++i) guid[8 + i] = static_cast<u8>(tail[i]);
        return guid;
    }

    /// Takes the baseline census and starts the worker. Idempotent.
    void start() {
        std::lock_guard lock(m_mutex);
        if (m_worker.joinable() || m_stopping) return;
        m_known = census();
        m_worker = std::thread([this] { worker_main(); });
    }

    /// Stops the worker and releases every thread waiting in call_guest.
    void stop() {
        std::thread worker;
        {
            std::lock_guard lock(m_mutex);
            m_stopping = true;
            worker = std::move(m_worker);
        }
        m_wake.notify_all();
        m_callback_done.notify_all();
        if (worker.joinable()) worker.join();
    }

    /// The host saw a device connect or disconnect. Any thread; never blocks.
    void wake() {
        {
            std::lock_guard lock(m_mutex);
            m_pending = true;
        }
        m_wake.notify_all();
    }

    [[nodiscard]] u64 subscribe(Listener listener) {
        std::lock_guard lock(m_mutex);
        const u64 id = m_next_listener++;
        m_listeners.emplace(id, std::make_shared<Listener>(std::move(listener)));
        return id;
    }
    /// Returns once no delivery to that listener is in progress.
    void unsubscribe(u64 id) {
        std::unique_lock lock(m_mutex);
        m_listeners.erase(id);
        if (std::this_thread::get_id() == m_delivering_thread) return;
        m_delivery_done.wait(lock, [&] { return m_delivering != id; });
    }

    /// Compares the device census with the previous one and delivers the
    /// difference, removals first, to every subscriber on the calling
    /// thread. The worker calls this; tests call it directly.
    void rescan() {
        std::vector<DeviceInterfaceEvent> events;
        std::vector<std::pair<u64, std::shared_ptr<Listener>>> listeners;
        {
            std::lock_guard scan(m_scan_mutex);
            auto now = census();
            std::lock_guard lock(m_mutex);
            for (const auto& [link, instance] : m_known) {
                if (!now.contains(link)) events.push_back(event(false, link, instance));
            }
            for (const auto& [link, instance] : now) {
                if (!m_known.contains(link)) events.push_back(event(true, link, instance));
            }
            m_known = std::move(now);
            listeners.assign(m_listeners.begin(), m_listeners.end());
        }
        if (events.empty()) return;
        for (const auto& [id, listener] : listeners) {
            {
                std::lock_guard lock(m_mutex);
                if (m_stopping || !m_listeners.contains(id)) continue;
                m_delivering = id;
                m_delivering_thread = std::this_thread::get_id();
            }
            (*listener)(events);
            {
                std::lock_guard lock(m_mutex);
                m_delivering = 0;
                m_delivering_thread = {};
            }
            m_delivery_done.notify_all();
        }
    }

    [[nodiscard]] GuestAddr alloc(usize bytes) {
        std::function<GuestAddr(usize)> fn;
        {
            std::lock_guard lock(m_mutex);
            fn = m_services.alloc;
        }
        return fn ? fn(bytes) : 0;
    }
    void free(GuestAddr block) {
        std::function<void(GuestAddr)> fn;
        {
            std::lock_guard lock(m_mutex);
            fn = m_services.free;
        }
        if (fn && block != 0) fn(block);
    }

    /// Runs `callback(args)` on a new guest thread and waits for it to
    /// return, so one registration's notifications arrive in order. False
    /// when the thread could not be started or the hub is stopping.
    [[nodiscard]] bool call_guest(GuestAddr callback, const std::array<u64, 5>& args) {
        std::unique_lock lock(m_mutex);
        if (m_stopping || !m_services.launch) return false;
        // Launched under the lock: on_thread_exit cannot run before the
        // thread id is recorded.
        const u32 tid = m_services.launch(callback, args);
        if (tid == 0) return false;
        m_callback_threads.insert(tid);
        m_callback_done.wait(lock, [&] {
            return m_stopping || !m_callback_threads.contains(tid);
        });
        return !m_callback_threads.contains(tid);
    }
    /// True while @p tid is a guest thread running a notification callback.
    [[nodiscard]] bool is_callback_thread(u32 tid) const {
        std::lock_guard lock(m_mutex);
        return m_callback_threads.contains(tid);
    }
    /// Every guest thread exit is reported here by the runtime.
    void on_thread_exit(u32 tid) {
        {
            std::lock_guard lock(m_mutex);
            if (m_callback_threads.erase(tid) == 0) return;
        }
        m_callback_done.notify_all();
    }

private:
    using Census = std::map<std::string, std::string>;  // symbolic link -> instance id

    [[nodiscard]] Census census() const {
        Census result;
        if (m_gamepads) {
            for (const auto& device : m_gamepads->devices()) {
                result.emplace(device.path(), device.instance_id());
            }
        }
        return result;
    }
    [[nodiscard]] static DeviceInterfaceEvent event(bool arrival, const std::string& link,
                                                    const std::string& instance) {
        return DeviceInterfaceEvent{arrival, hid_interface_class(), link, instance};
    }
    void worker_main() {
        std::unique_lock lock(m_mutex);
        while (!m_stopping) {
            m_wake.wait(lock, [&] { return m_stopping || m_pending; });
            if (m_stopping) break;
            m_pending = false;
            lock.unlock();
            rescan();
            lock.lock();
        }
    }

    std::shared_ptr<GamepadHidCatalog> m_gamepads;
    mutable std::mutex m_mutex;
    std::mutex m_scan_mutex;
    std::condition_variable m_wake;
    std::condition_variable m_callback_done;
    std::condition_variable m_delivery_done;
    GuestServices m_services;
    Census m_known;
    std::map<u64, std::shared_ptr<Listener>> m_listeners;
    std::unordered_set<u32> m_callback_threads;
    u64 m_next_listener{1};
    u64 m_delivering{0};
    std::thread::id m_delivering_thread{};
    bool m_pending{false};
    bool m_stopping{false};
    std::thread m_worker;
};

} // namespace vitreo::winapi
