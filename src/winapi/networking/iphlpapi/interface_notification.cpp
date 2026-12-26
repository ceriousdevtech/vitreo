/// @file interface_notification.cpp
/// @brief NotifyIpInterfaceChange / CancelMibChangeNotify2 over the host route
///        socket.
///
/// Contract: Microsoft Learn (netioapi.h) plus
/// tools/oracle_probe/netio_notify_route_probe (x86 = x64):
///   - Family must be AF_UNSPEC, AF_INET or AF_INET6, else
///     ERROR_INVALID_PARAMETER with *NotificationHandle = NULL.
///   - InitialNotification calls the callback SYNCHRONOUSLY on the registering
///     thread, before the function returns, once per family (twice for
///     AF_UNSPEC), with Row = NULL and MibInitialNotification.
///   - A NULL Callback is accepted and never called. A NULL NotificationHandle
///     pointer is not validated (Windows faults writing through it).
///   - Later changes call back on a system thread, serialized per
///     registration, with a Row holding only Family, InterfaceLuid and
///     InterfaceIndex.
///   - CancelMibChangeNotify2(NULL) is ERROR_INVALID_HANDLE (Learn says
///     ERROR_INVALID_PARAMETER; Windows returns 6). Cancel waits for a callback
///     in progress, which is why Learn forbids calling it from the callback.
///
/// An IP interface is an (address family, interface) binding; it exists while
/// the host interface carries an address of that family. A change to its
/// operational state, MTU or addresses is MibParameterNotification.
///
/// NotifyUnicastIpAddressChange shares the watcher and the delivery rules
/// (tools/oracle_probe/net_staples_probe "NotifyUnicastIpAddressChange",
/// x86 = x64): the same family check (ERROR_INVALID_PARAMETER with
/// *NotificationHandle = NULL), the synchronous initial notification once per
/// family with Row = NULL and MibInitialNotification, a NULL Callback accepted.
/// A unicast address appearing is MibAddInstance and disappearing
/// MibDeleteInstance; its Row (MIB_UNICASTIPADDRESS_ROW, 80 bytes on both
/// bitnesses) holds only Address, InterfaceLuid and InterfaceIndex, as Learn
/// says.
///
/// NotifyRouteChange2 (Learn netioapi.h) is the same registration over the
/// route table: the same Family validation, InitialNotification and
/// CancelMibChangeNotify2; a route appearing is MibAddInstance, disappearing
/// MibDeleteInstance, a changed metric MibParameterNotification. Its Row is
/// a MIB_IPFORWARD_ROW2 (104 bytes on both bitnesses; offsets from
/// netio_notify_route_probe "row2" line) carrying InterfaceLuid,
/// InterfaceIndex, DestinationPrefix and NextHop.

#include "iphlpapi_internal.hpp"
#include "iphlpapi_state.hpp"
#include "winapi/networking/route_state.hpp"

#include <netinet/in.h>

#include <cstring>
#include <deque>
#include <map>
#include <tuple>

namespace vitreo::winapi::inline iphlpapi {

namespace {

constexpr u32 kMibParameterNotification = 0;
constexpr u32 kMibAddInstance = 1;
constexpr u32 kMibDeleteInstance = 2;
constexpr u32 kMibInitialNotification = 3;
constexpr u32 kAfUnspec = 0;
constexpr usize kIpInterfaceRowSize = 168;   // sizeof(MIB_IPINTERFACE_ROW), x86 = x64
constexpr usize kUnicastRowSize = 80;        // sizeof(MIB_UNICASTIPADDRESS_ROW), x86 = x64
constexpr usize kUnicastRowLuid = 32;
constexpr usize kUnicastRowIndex = 40;
constexpr usize kForwardRow2Size = 104;      // sizeof(MIB_IPFORWARD_ROW2), x86 = x64
constexpr u16 kGuestAfInet6 = 23;

/// A route's identity in notifications: family, destination prefix, next
/// hop and interface.
struct RouteKey {
    u16 family;
    std::array<u8, 16> destination;
    u8 prefix_length;
    std::array<u8, 16> next_hop;
    u32 index;
    auto operator<=>(const RouteKey&) const = default;
};
struct RouteValue {
    u64 luid = 0;
    u32 metric = 0;
    bool operator==(const RouteValue&) const = default;
};
using RouteTable = std::map<RouteKey, RouteValue>;

std::array<u8, 16> address_bytes(const sockaddr_storage& sa, u16* family) {
    std::array<u8, 16> b{};
    if (sa.ss_family == AF_INET) {
        *family = iphlp::kGuestAfInet;
        const auto* in = reinterpret_cast<const sockaddr_in*>(&sa);
        std::memcpy(b.data(), &in->sin_addr, 4);
    } else if (sa.ss_family == AF_INET6) {
        *family = kGuestAfInet6;
        const auto* in6 = reinterpret_cast<const sockaddr_in6*>(&sa);
        std::memcpy(b.data(), &in6->sin6_addr, 16);
    } else {
        *family = 0;
    }
    return b;
}

RouteTable snapshot_routes() {
    RouteTable table;
    const auto result = networking::host_route_state().query_routes(0);
    for (const auto& row : result.rows) {
        u16 family = 0, hop_family = 0;
        const auto destination = address_bytes(row.destination, &family);
        const auto next_hop = address_bytes(row.next_hop, &hop_family);
        if (family == 0) continue;
        table[RouteKey{family, destination, row.prefix_length, next_hop, row.index}] =
            RouteValue{row.luid, row.metric};
    }
    return table;
}

struct IpInterfaceKey {
    u16 family;
    u32 index;
    auto operator<=>(const IpInterfaceKey&) const = default;
};

struct IpInterfaceState {
    u64 luid = 0;
    u32 oper_status = 0;
    u32 mtu = 0;
    std::vector<iphlp::NetAddress> addresses;
    bool operator==(const IpInterfaceState&) const = default;
};

using IpInterfaceTable = std::map<IpInterfaceKey, IpInterfaceState>;

struct UnicastKey {
    u16 family;
    u32 index;
    std::array<u8, 16> bytes;
    u32 scope_id;
    auto operator<=>(const UnicastKey&) const = default;
};
using UnicastTable = std::map<UnicastKey, u64>;   // -> interface LUID

UnicastTable snapshot_unicast(const iphlp::Snapshot& snapshot) {
    UnicastTable table;
    for (const auto& iface : snapshot.interfaces) {
        for (const auto& unicast : iface.unicast) {
            table[UnicastKey{unicast.address.family, iface.index, unicast.address.bytes,
                             unicast.address.scope_id}] = iface.luid;
        }
    }
    return table;
}

IpInterfaceTable snapshot_ip_interfaces(const iphlp::Snapshot& snapshot) {
    IpInterfaceTable table;
    for (const auto& iface : snapshot.interfaces) {
        for (const auto& unicast : iface.unicast) {
            auto& state = table[IpInterfaceKey{unicast.address.family, iface.index}];
            state.luid = iface.luid;
            state.oper_status = iface.oper_status;
            state.mtu = iface.ip_mtu;
            state.addresses.push_back(unicast.address);
        }
    }
    for (auto& [key, state] : table) {
        std::sort(state.addresses.begin(), state.addresses.end(),
                  [](const auto& a, const auto& b) {
                      return std::tie(a.family, a.bytes, a.scope_id) <
                             std::tie(b.family, b.bytes, b.scope_id);
                  });
    }
    return table;
}

}  // namespace

struct InterfaceChangeState {
    struct Event {
        IpInterfaceKey key;
        u64 luid;
        u32 type;
        std::optional<UnicastKey> address;   ///< set for unicast address events
        std::optional<RouteKey> route;       ///< set for route events
    };
    enum class Kind { Interface, Unicast, Route };
    struct Registration {
        Handle handle = NULL_HANDLE;
        bool unicast = false;   ///< NotifyUnicastIpAddressChange
        Kind kind = Kind::Interface;
        u16 family = 0;
        GuestAddr callback = 0;
        GuestAddr context = 0;
        bool wide = true;
        std::mutex mutex;
        std::condition_variable wake;
        std::deque<Event> queue;
        bool cancelled = false;
        std::thread worker;
    };

    std::mutex mutex;
    std::unordered_map<Handle, std::shared_ptr<Registration>> registrations;
    IpInterfaceTable interfaces;
    UnicastTable unicast;
    RouteTable routes;
    int route_fd = -1;
    std::jthread watcher;

    /// Start the route-socket watcher once. Called with @ref mutex held.
    bool start() {
#ifdef __APPLE__
        if (route_fd >= 0) return true;
        route_fd = ::socket(PF_ROUTE, SOCK_RAW, AF_UNSPEC);
        if (route_fd < 0) return false;
        const auto snapshot = iphlp::snapshot_host_interfaces(iphlp::SnapshotDetail::Identity);
        interfaces = snapshot_ip_interfaces(snapshot);
        unicast = snapshot_unicast(snapshot);
        routes = snapshot_routes();
        watcher = std::jthread([this](std::stop_token stop) { watch(stop); });
        return true;
#else
        return false;
#endif
    }

    void watch(const std::stop_token& stop) {
        while (!stop.stop_requested()) {
            pollfd descriptor{route_fd, POLLIN, 0};
            const int ready = ::poll(&descriptor, 1, 100);
            if (ready <= 0) continue;
            std::array<u8, 8192> message;
            if (::read(route_fd, message.data(), message.size()) <= 0) continue;
            // A configuration change arrives as a burst of routing messages;
            // let it settle so one change is one notification.
            for (;;) {
                pollfd more{route_fd, POLLIN, 0};
                if (::poll(&more, 1, 50) <= 0) break;
                (void)::read(route_fd, message.data(), message.size());
            }
            const auto snapshot = iphlp::snapshot_host_interfaces(iphlp::SnapshotDetail::Identity);
            publish(snapshot_ip_interfaces(snapshot), snapshot_unicast(snapshot), snapshot_routes());
        }
    }

    void publish(IpInterfaceTable current, UnicastTable current_unicast, RouteTable current_routes) {
        std::vector<Event> events;
        std::vector<Event> address_events;
        std::vector<Event> route_events;
        std::lock_guard lock(mutex);
        for (const auto& [key, value] : current_routes) {
            const auto previous = routes.find(key);
            if (previous == routes.end()) {
                route_events.push_back({{key.family, key.index}, value.luid, kMibAddInstance, std::nullopt, key});
            } else if (!(previous->second == value)) {
                route_events.push_back(
                    {{key.family, key.index}, value.luid, kMibParameterNotification, std::nullopt, key});
            }
        }
        for (const auto& [key, value] : routes) {
            if (!current_routes.contains(key)) {
                route_events.push_back({{key.family, key.index}, value.luid, kMibDeleteInstance, std::nullopt, key});
            }
        }
        routes = std::move(current_routes);
        for (const auto& [key, luid] : current_unicast) {
            if (!unicast.contains(key)) {
                address_events.push_back({{key.family, key.index}, luid, kMibAddInstance, key, std::nullopt});
            }
        }
        for (const auto& [key, luid] : unicast) {
            if (!current_unicast.contains(key)) {
                address_events.push_back({{key.family, key.index}, luid, kMibDeleteInstance, key, std::nullopt});
            }
        }
        unicast = std::move(current_unicast);
        for (const auto& [key, state] : current) {
            const auto previous = interfaces.find(key);
            if (previous == interfaces.end()) {
                events.push_back({key, state.luid, kMibAddInstance, std::nullopt, std::nullopt});
            } else if (!(previous->second == state)) {
                events.push_back({key, state.luid, kMibParameterNotification, std::nullopt, std::nullopt});
            }
        }
        for (const auto& [key, state] : interfaces) {
            if (!current.contains(key)) {
                events.push_back({key, state.luid, kMibDeleteInstance, std::nullopt, std::nullopt});
            }
        }
        interfaces = std::move(current);
        if (events.empty() && address_events.empty() && route_events.empty()) return;
        for (auto& [handle, registration] : registrations) {
            std::lock_guard registration_lock(registration->mutex);
            const auto& list = registration->kind == Kind::Unicast ? address_events
                               : registration->kind == Kind::Route ? route_events
                                                                   : events;
            for (const Event& event : list) {
                if (registration->family == kAfUnspec ||
                    registration->family == event.key.family) {
                    registration->queue.push_back(event);
                }
            }
            registration->wake.notify_all();
        }
    }

    ~InterfaceChangeState() {
        watcher.request_stop();
        if (watcher.joinable()) watcher.join();
        std::vector<std::shared_ptr<Registration>> remaining;
        {
            std::lock_guard lock(mutex);
            for (auto& [handle, registration] : registrations) {
                remaining.push_back(registration);
            }
            registrations.clear();
        }
        for (auto& registration : remaining) {
            {
                std::lock_guard registration_lock(registration->mutex);
                registration->cancelled = true;
            }
            registration->wake.notify_all();
            if (registration->worker.joinable()) registration->worker.join();
        }
        if (route_fd >= 0) ::close(route_fd);
    }
};

void InterfaceChangeStateDeleter::operator()(InterfaceChangeState* state) const {
    delete state;
}

std::unique_ptr<InterfaceChangeState, InterfaceChangeStateDeleter>
make_interface_change_state() {
    return std::unique_ptr<InterfaceChangeState, InterfaceChangeStateDeleter>(
        new InterfaceChangeState());
}

void IphlpapiManager::set_guest_callbacks(GuestCall guest_call,
                                          ThreadManager* threads) {
    m_guest_call = std::move(guest_call);
    m_threads = threads;
}

namespace {

/// Delivers one registration's change notifications, serialized, each on a new
/// guest thread as Windows uses a system worker thread.
void run_interface_change_worker(
        const std::shared_ptr<InterfaceChangeState::Registration>& registration,
        ThreadManager* threads, HeapManager* heap, GuestMemory* memory,
        SyncManager* sync) {
    // A stable tid that is never a real guest thread, as RegisterWait's
    // waiter thread uses, so sync waits are not attributed to the UI thread.
    const u32 service_tid = 0xF1000000u | (registration->handle & 0x00FFFFFFu);
    ThreadManager::set_current_thread_id(service_tid);
    ThreadManager::ServiceThreadScope service_thread(threads, service_tid);
    for (;;) {
        InterfaceChangeState::Event event{};
        {
            std::unique_lock lock(registration->mutex);
            registration->wake.wait(lock, [&] {
                return registration->cancelled || !registration->queue.empty();
            });
            if (registration->cancelled) return;
            event = registration->queue.front();
            registration->queue.pop_front();
        }
        if (registration->callback == 0 || threads == nullptr || heap == nullptr ||
            memory == nullptr || sync == nullptr) {
            continue;
        }
        const usize row_size = registration->kind == InterfaceChangeState::Kind::Route ? kForwardRow2Size
                               : registration->unicast                                  ? kUnicastRowSize
                                                                                        : kIpInterfaceRowSize;
        const u64 row = heap->heap_alloc(heap->get_process_heap(), 0x8 /*HEAP_ZERO_MEMORY*/, row_size);
        if (row == 0) continue;
        if (event.route) {
            // MIB_IPFORWARD_ROW2: InterfaceLuid 0, InterfaceIndex 8,
            // DestinationPrefix (SOCKADDR_INET 12, PrefixLength 40), NextHop 44.
            const auto put_address = [&](u64 at, const std::array<u8, 16>& bytes) {
                (void)memory->write_u16(at, event.route->family);
                if (event.route->family == iphlp::kGuestAfInet) {
                    (void)memory->write_bytes(at + 4, bytes.data(), 4);
                } else {
                    (void)memory->write_bytes(at + 8, bytes.data(), 16);
                }
            };
            (void)memory->write_u64(row + 0, event.luid);
            (void)memory->write_u32(row + 8, event.route->index);
            put_address(row + 12, event.route->destination);
            (void)memory->write_u8(row + 40, event.route->prefix_length);
            put_address(row + 44, event.route->next_hop);
        } else if (event.address) {
            // Address: SOCKADDR_INET (IPv4 sin_addr at 4; IPv6 sin6_addr at 8,
            // sin6_scope_id at 24), then InterfaceLuid and InterfaceIndex.
            (void)memory->write_u16(row + 0, event.key.family);
            if (event.key.family == iphlp::kGuestAfInet) {
                (void)memory->write_bytes(row + 4, event.address->bytes.data(), 4);
            } else {
                (void)memory->write_bytes(row + 8, event.address->bytes.data(), 16);
                (void)memory->write_u32(row + 24, event.address->scope_id);
            }
            (void)memory->write_u64(row + kUnicastRowLuid, event.luid);
            (void)memory->write_u32(row + kUnicastRowIndex, event.key.index);
        } else {
            (void)memory->write_u16(row + 0, event.key.family);
            (void)memory->write_u64(row + 8, event.luid);
            (void)memory->write_u32(row + 16, event.key.index);
        }
        u32 tid = 0;
        const Handle thread = threads->create_thread(
            0, registration->callback, registration->context, 0, &tid, row);
        if (thread != INVALID_HANDLE && thread != 0) {
            if (auto* guest_thread = threads->get_thread(tid)) guest_thread->launched = true;
            threads->run_async(tid, registration->callback, registration->context,
                               row, event.type, 3);
            // Serialized: the next notification waits for this callback.
            (void)sync->wait_for_single_object(thread, INFINITE_WAIT);
            threads->close_thread_handle(thread);
        }
        (void)heap->heap_free(heap->get_process_heap(), 0, row);
    }
}

}  // namespace

void IphlpapiManager::impl_NotifyIpInterfaceChange(Marshaler& m) {
    // NETIO_STATUS NotifyIpInterfaceChange(ADDRESS_FAMILY Family,
    //     PIPINTERFACE_CHANGE_CALLBACK Callback, PVOID CallerContext,
    //     BOOLEAN InitialNotification, HANDLE* NotificationHandle)
    register_change_notification(m, false);
}

void IphlpapiManager::impl_NotifyRouteChange2(Marshaler& m) {
    // NETIO_STATUS NotifyRouteChange2(ADDRESS_FAMILY AddressFamily,
    //     PIPFORWARD_CHANGE_CALLBACK Callback, PVOID CallerContext,
    //     BOOLEAN InitialNotification, HANDLE* NotificationHandle)
    register_change_notification(m, false, true);
}

void IphlpapiManager::impl_NotifyUnicastIpAddressChange(Marshaler& m) {
    // NETIO_STATUS NotifyUnicastIpAddressChange(ADDRESS_FAMILY Family,
    //     PUNICAST_IPADDRESS_CHANGE_CALLBACK Callback, PVOID CallerContext,
    //     BOOLEAN InitialNotification, HANDLE* NotificationHandle)
    register_change_notification(m, true);
}

void IphlpapiManager::register_change_notification(Marshaler& m, bool unicast, bool route) {
    const char* const api = route     ? "NotifyRouteChange2"
                            : unicast ? "NotifyUnicastIpAddressChange"
                                      : "NotifyIpInterfaceChange";
    const u16 family = static_cast<u16>(m.arg(0));
    const GuestAddr callback = m.arg_ptr(1);
    const GuestAddr context = m.arg_ptr(2);
    const bool initial = (m.arg(3) & 0xFFu) != 0;
    const GuestAddr handle_out = m.arg_ptr(4);
    const bool wide = m.cpu_is_64bit();
    const auto write_handle = [&](u64 value) {
        if (handle_out == 0) return;
        if (wide) (void)m.memory().write_u64(handle_out, value);
        else (void)m.memory().write_u32(handle_out, static_cast<u32>(value));
    };
    if (family != kAfUnspec && family != iphlp::kGuestAfInet &&
        family != iphlp::kGuestAfInet6) {
        write_handle(0);
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    auto& notifications = *m_notifications;
    if (!notifications.handles || !notifications.sync || !m_threads || !m_guest_call) {
        static std::once_flag once[3];
        std::call_once(once[route ? 2 : (unicast ? 1 : 0)], [api] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED iphlpapi!%s: "
                                 "guest callback or handle managers are not configured\n", api);
        });
        write_handle(0);
        m.set_return(ERROR_NOT_SUPPORTED);
        return;
    }
    {
        std::lock_guard lock(notifications.mutex);
        notifications.memory = &m.memory();
    }
    auto& state = *m_interface_changes;
    auto registration = std::make_shared<InterfaceChangeState::Registration>();
    registration->unicast = unicast;
    registration->kind = route     ? InterfaceChangeState::Kind::Route
                         : unicast ? InterfaceChangeState::Kind::Unicast
                                   : InterfaceChangeState::Kind::Interface;
    registration->family = family;
    registration->callback = callback;
    registration->context = context;
    registration->wide = wide;
    {
        std::lock_guard lock(state.mutex);
        if (!state.start()) {
            static std::once_flag once[3];
            std::call_once(once[route ? 2 : (unicast ? 1 : 0)], [api] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED iphlpapi!%s: "
                                     "host route notification backend unavailable\n", api);
            });
            write_handle(0);
            m.set_return(ERROR_NOT_SUPPORTED);
            return;
        }
        registration->handle = notifications.handles->allocate(
            HandleType::NetworkNotification, nullptr, HandleFlags::ProtectFromClose);
        if (registration->handle == NULL_HANDLE) {
            write_handle(0);
            m.set_return(error_codes::ERROR_NOT_ENOUGH_MEMORY);
            return;
        }
        state.registrations[registration->handle] = registration;
    }
    registration->worker = std::thread(
        [registration, threads = m_threads, heap = m_heap, memory = &m.memory(),
         sync = notifications.sync] {
            run_interface_change_worker(registration, threads, heap, memory, sync);
        });
    write_handle(registration->handle);

    if (initial && callback != 0) {
        const auto notify_initial = [&] {
            const u64 args[3] = {context, 0, kMibInitialNotification};
            (void)m_guest_call(callback, args, 3, wide);
        };
        if (family == kAfUnspec) {
            notify_initial();   // IPv4
            notify_initial();   // IPv6
        } else {
            notify_initial();
        }
    }
    m.set_return(NO_ERROR);
}

void IphlpapiManager::impl_CancelMibChangeNotify2(Marshaler& m) {
    // NETIO_STATUS CancelMibChangeNotify2(HANDLE NotificationHandle)
    const Handle handle = static_cast<Handle>(m.arg(0));
    std::shared_ptr<InterfaceChangeState::Registration> registration;
    {
        auto& state = *m_interface_changes;
        std::lock_guard lock(state.mutex);
        const auto found = state.registrations.find(handle);
        if (handle != NULL_HANDLE && found != state.registrations.end()) {
            registration = found->second;
            state.registrations.erase(found);
        }
    }
    if (!registration) {
        m.set_return(error_codes::ERROR_INVALID_HANDLE);
        return;
    }
    {
        std::lock_guard lock(registration->mutex);
        registration->cancelled = true;
        registration->queue.clear();
    }
    registration->wake.notify_all();
    if (registration->worker.joinable()) registration->worker.join();
    auto& notifications = *m_notifications;
    if (notifications.handles) {
        (void)notifications.handles->set_flags(handle, HandleFlags::ProtectFromClose, 0);
        (void)notifications.handles->close(handle);
    }
    m.set_return(NO_ERROR);
}

} // namespace vitreo::winapi::iphlpapi
