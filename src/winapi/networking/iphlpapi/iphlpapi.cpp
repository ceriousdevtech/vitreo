/// @file iphlpapi.cpp
/// @brief IphlpapiManager construction, the thread compartment APIs and the
///        iphlpapi.dll export table.
///
/// The API families live in the sibling files: tcp_table.cpp, if_table.cpp,
/// adapter_info.cpp, adapter_addresses.cpp, connectivity.cpp,
/// address_notification.cpp, if_row2.cpp, interface_convert.cpp, icmp.cpp
/// and dhcpcsvc.cpp.

#include "iphlpapi_internal.hpp"
#include "iphlpapi_state.hpp"
#include "ipv6_route_projection.hpp"
#include "winapi/networking/route_state.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/networking/net_recorder.hpp"

#include <limits>

namespace vitreo::winapi::inline iphlpapi {
namespace {

constexpr u32 kIpv4OnLinkMetric = 256; // Windows connected and intrinsic IPv4 probes

sockaddr_storage route_ipv4(u32 network_order) {
    sockaddr_storage address{};
    auto& ipv4 = reinterpret_cast<sockaddr_in&>(address);
    ipv4.sin_family = AF_INET;
    ipv4.sin_addr.s_addr = network_order;
    return address;
}

bool has_interface_address(const iphlp::Snapshot& snapshot, u32 address) {
    return std::ranges::any_of(snapshot.interfaces, [address](const auto& iface) {
        return std::ranges::any_of(iface.unicast, [address](const auto& unicast) {
            return unicast.address.is_v4() && unicast.address.v4_network_order() == address;
        });
    });
}

networking::RouteEntry interface_route(const iphlp::HostInterface& iface) {
    // SDK ipmib.h/nldef.h and the connected/default Windows route probes.
    networking::RouteEntry row;
    row.luid = iface.luid;
    row.index = iface.index;
    row.autoconfigure_address = true;
    row.alternate_metrics.fill(std::numeric_limits<u32>::max());
    return row;
}

void append_connected_routes(std::vector<networking::Ipv4RouteAdmission>& routes,
                             const iphlp::Snapshot& snapshot, const iphlp::HostInterface& iface) {
    if (iface.ipv4_metric > std::numeric_limits<u32>::max() - kIpv4OnLinkMetric) return;
    for (const auto& unicast : iface.unicast) {
        const u8 prefix = unicast.prefix_length;
        if (!unicast.address.is_v4() || prefix == 0 || prefix > 30) continue;
        const u32 host = ntohl(unicast.address.v4_network_order());
        const u32 mask = std::numeric_limits<u32>::max() << (32 - prefix);
        const u32 network = host & mask;
        const u32 broadcast = network | ~mask;
        // A routing-socket lookup is read-only. Use a peer address so the
        // resulting route is the connected subnet, not a local host row.
        for (u32 peer = broadcast - 1; peer > network; --peer) {
            const u32 address = htonl(peer);
            if (has_interface_address(snapshot, address) ||
                std::ranges::any_of(iface.gateways, [address](const auto& gateway) {
                    return gateway.is_v4() && gateway.v4_network_order() == address;
                })) continue;
            auto row = interface_route(iface);
            row.destination = route_ipv4(htonl(network));
            row.next_hop = route_ipv4(INADDR_ANY);
            row.prefix_length = prefix;
            row.valid_lifetime = row.preferred_lifetime = std::numeric_limits<u32>::max();
            row.metric = kIpv4OnLinkMetric;
            row.legacy_metric = iface.ipv4_metric + kIpv4OnLinkMetric;
            row.type = 3;     // MIB_IPROUTE_TYPE_DIRECT
            row.protocol = 2; // MIB_IPPROTO_LOCAL
            routes.push_back({row, address, 0});
            break;
        }
    }
}

void append_interface_owned_routes(std::vector<networking::Ipv4RouteAdmission>& routes,
                                   const iphlp::HostInterface& iface) {
    if (iface.ipv4_metric > std::numeric_limits<u32>::max() - kIpv4OnLinkMetric) return;
    auto row = interface_route(iface);
    row.next_hop = route_ipv4(INADDR_ANY);
    row.valid_lifetime = row.preferred_lifetime = std::numeric_limits<u32>::max();
    row.metric = kIpv4OnLinkMetric;
    row.legacy_metric = iface.ipv4_metric + kIpv4OnLinkMetric;
    row.type = 3;     // MIB_IPROUTE_TYPE_DIRECT
    row.protocol = 2; // MIB_IPPROTO_LOCAL
    row.prefix_length = 32;
    row.loopback = true;
    using networking::Ipv4RouteBacking;
    if (iface.host_flags & IFF_BROADCAST) {
        // RFC 3927 section 2.6.2: the well-known link-local prefix is
        // reached directly even when our IPv4 source is a routable address.
        // The capsule owns this projection only when Darwin selects it.
        constexpr u32 link_local = 0xA9FE0000u;
        auto link_local_row = row;
        link_local_row.destination = route_ipv4(htonl(link_local));
        link_local_row.prefix_length = 16;
        link_local_row.loopback = false;
        link_local_row.origin = 1; // NlroWellKnown
        routes.push_back({link_local_row, htonl(link_local + 0x0101), 0});
    }
    for (const auto& unicast : iface.unicast) {
        if (!unicast.address.is_v4()) continue;
        const u32 address = unicast.address.v4_network_order();
        row.destination = route_ipv4(address);
        routes.push_back({row, address, 0, Ipv4RouteBacking::LocalAddress});
    }
    if (iface.host_flags & IFF_BROADCAST) {
        row.destination = route_ipv4(INADDR_BROADCAST);
        routes.push_back({row, INADDR_BROADCAST, 0, Ipv4RouteBacking::LimitedBroadcast});
    }
    if (iface.host_flags & IFF_MULTICAST) {
        row.destination = route_ipv4(htonl(INADDR_UNSPEC_GROUP));
        row.prefix_length = 4;
        row.loopback = false;
        row.origin = 1; // NlroWellKnown
        routes.push_back({row, htonl(INADDR_UNSPEC_GROUP), 0, Ipv4RouteBacking::Multicast});
    }
}

void append_dhcp_default(std::vector<networking::Ipv4RouteAdmission>& routes,
                         const iphlp::HostInterface& iface, i64 now) {
    constexpr u8 routers_option = 3; // RFC 2132
    constexpr u8 lease_option = 51; // RFC 2132
    // RFC 3442 requires the Router option to be ignored when the classless
    // option is present. Do not attribute those routes to this simpler case.
    if (!iface.dhcp_enabled || iface.lease_obtained <= 0 || iface.lease_obtained > now ||
        iface.lease_expires <= now || iface.dhcp_options.contains(121) ||
        iface.dhcp_options.contains(249)) return;
    const auto routers = iface.dhcp_options.find(routers_option);
    const auto lease = iface.dhcp_options.find(lease_option);
    if (routers == iface.dhcp_options.end() || routers->second.size() != sizeof(u32) ||
        lease == iface.dhcp_options.end() || lease->second.size() != sizeof(u32)) return;
    u32 gateway = 0;
    u32 lease_seconds = 0;
    std::memcpy(&gateway, routers->second.data(), sizeof(gateway));
    std::memcpy(&lease_seconds, lease->second.data(), sizeof(lease_seconds));
    lease_seconds = ntohl(lease_seconds);
    if (gateway == INADDR_ANY || static_cast<i64>(lease_seconds) != iface.lease_expires - iface.lease_obtained ||
        !std::ranges::any_of(iface.gateways, [gateway](const auto& address) {
            return address.is_v4() && address.v4_network_order() == gateway;
        })) return;

    // iphlp_dhcp_default_route_probe matched both lifetimes to the lease
    // duration and verified a zero route metric offset on Windows.
    auto row = interface_route(iface);
    row.destination = route_ipv4(INADDR_ANY);
    row.next_hop = route_ipv4(gateway);
    row.valid_lifetime = row.preferred_lifetime = lease_seconds;
    row.legacy_metric = iface.ipv4_metric;
    row.immortal = true;
    row.type = 4;     // MIB_IPROUTE_TYPE_INDIRECT
    row.protocol = 3; // MIB_IPPROTO_NETMGMT
    routes.push_back({row, INADDR_ANY, iface.lease_expires});
    if (iface.ipv4_metric > std::numeric_limits<u32>::max() - kIpv4OnLinkMetric) return;

    // IPMonitor's IPv4 route list installs an on-link host route to the
    // configured router. This capsule policy ties the companion to the same
    // DHCP configuration and lease as its admitted default.
    row.destination = route_ipv4(gateway);
    row.next_hop = route_ipv4(INADDR_ANY);
    row.prefix_length = 32;
    row.metric = kIpv4OnLinkMetric;
    row.legacy_metric = iface.ipv4_metric + kIpv4OnLinkMetric;
    row.immortal = false;
    row.type = 3; // MIB_IPROUTE_TYPE_DIRECT
    routes.push_back({row, gateway, iface.lease_expires, networking::Ipv4RouteBacking::DhcpRouter});
}

} // namespace

void IphlpapiManager::impl_GetCurrentThreadCompartmentId(Marshaler& m) {
    std::lock_guard lock(m_compartments->mutex);
    const auto tid = ThreadManager::get_current_thread_id_static();
    const auto [it, inserted] = m_compartments->thread_ids.try_emplace(tid, kDefaultCompartmentId);
    (void)inserted;
    set_last_error(0);
    m.set_return(it->second);
}

void IphlpapiManager::impl_SetCurrentThreadCompartmentId(Marshaler& m) {
    const auto requested = m.arg32(0);
    set_last_error(0);
    // Zero restores the default; IDs absent from this capsule do not exist.
    if (requested != 0 && requested != kDefaultCompartmentId) {
        m.set_return(kCompartmentNotFound);
        return;
    }
    std::lock_guard lock(m_compartments->mutex);
    m_compartments->thread_ids[ThreadManager::get_current_thread_id_static()] = kDefaultCompartmentId;
    m.set_return(0);
}

IphlpapiManager::IphlpapiManager() : m_compartments(std::make_unique<CompartmentState>()), m_icmp(std::make_unique<IcmpState>()), m_notifications(std::make_unique<NotificationState>()), m_interface_changes(make_interface_change_state()) {}
IphlpapiManager::~IphlpapiManager() = default;

void IphlpapiManager::initialize_capsule_route_state() {
    const auto snapshot = iphlp::snapshot_host_interfaces(iphlp::SnapshotDetail::Full);
    const i64 now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::vector<networking::Ipv4RouteAdmission> routes;
    if (snapshot.ok) {
        for (const auto& iface : snapshot.interfaces) {
            if (iface.loopback || !iface.hardware || !iface.ipv4_enabled ||
                iface.oper_status != kIfOperStatusUp || iface.index == 0 || iface.luid == 0) continue;
            append_connected_routes(routes, snapshot, iface);
            append_interface_owned_routes(routes, iface);
            append_dhcp_default(routes, iface, now);
        }
    }
    const auto native_ipv6 = networking::read_host_route_inventory(23);
    networking::Ipv6RouteDescription describe_ipv6;
    if (snapshot.ok && native_ipv6.status == networking::RouteStatus::Complete) {
        auto ipv6 = std::make_shared<networking::Ipv6RouteProjection>(native_ipv6.routes, snapshot);
        describe_ipv6 = [ipv6 = std::move(ipv6)](const networking::HostRoute& route) {
            return ipv6->describe(route);
        };
    }
    m_capsule_route_state = networking::open_capsule_route_state(routes, std::move(describe_ipv6));
    m_route_state = m_capsule_route_state.get();
}

void IphlpapiManager::set_notification_managers(HandleTable& handles, SyncManager& sync) {
    m_notifications->handles = &handles;
    m_notifications->sync = &sync;
}

namespace {
constexpr ExportRow<IphlpapiManager> kIphlpapiExports[] = {
    row<IphlpapiManager, &IphlpapiManager::impl_IcmpCreateFile>("IcmpCreateFile", 0, 0),
    row<IphlpapiManager, &IphlpapiManager::impl_IcmpCloseHandle>("IcmpCloseHandle", 0, 4),
    row<IphlpapiManager, &IphlpapiManager::impl_IcmpSendEcho>("IcmpSendEcho", 0, 32),
    row<IphlpapiManager, &IphlpapiManager::impl_IcmpSendEcho2>("IcmpSendEcho2", 0, 44),
    row<IphlpapiManager, &IphlpapiManager::impl_IcmpSendEcho2Ex>("IcmpSendEcho2Ex", 0, 48),
    row<IphlpapiManager, &IphlpapiManager::impl_IcmpParseReplies>("IcmpParseReplies", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_Icmp6CreateFile>("Icmp6CreateFile", 0, 0),
    row<IphlpapiManager, &IphlpapiManager::impl_Icmp6SendEcho2>("Icmp6SendEcho2", 0, 48),
    row<IphlpapiManager, &IphlpapiManager::impl_Icmp6ParseReplies>("Icmp6ParseReplies", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_GetIfTable>("GetIfTable", 0, 12),
    row<IphlpapiManager, &IphlpapiManager::impl_GetIpAddrTable>("GetIpAddrTable", 0, 12),
    row<IphlpapiManager, &IphlpapiManager::impl_GetIfEntry>("GetIfEntry", 0, 4),
    row<IphlpapiManager, &IphlpapiManager::impl_GetAdaptersInfo>("GetAdaptersInfo", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_GetExtendedTcpTable>("GetExtendedTcpTable", 0, 24),
    row<IphlpapiManager, &IphlpapiManager::impl_GetTcpTable>("GetTcpTable", 0, 12),
    row<IphlpapiManager, &IphlpapiManager::impl_GetUdpTable>("GetUdpTable", 0, 12),
    row<IphlpapiManager, &IphlpapiManager::impl_GetIpForwardTable>("GetIpForwardTable", 0, 12),
    row<IphlpapiManager, &IphlpapiManager::impl_GetIpNetTable>("GetIpNetTable", 0, 12),
    row<IphlpapiManager, &IphlpapiManager::impl_SendARP>("SendARP", 0, 16),
    row<IphlpapiManager, &IphlpapiManager::impl_GetNumberOfInterfaces>("GetNumberOfInterfaces", 0, 4),
    row<IphlpapiManager, &IphlpapiManager::impl_GetUnicastIpAddressTable>("GetUnicastIpAddressTable", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_GetPerAdapterInfo>("GetPerAdapterInfo", 0, 12),
    row<IphlpapiManager, &IphlpapiManager::impl_NotifyRouteChange>("NotifyRouteChange", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_GetNetworkParams>("GetNetworkParams", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_GetAdaptersAddresses>("GetAdaptersAddresses", 0, 20),
    row<IphlpapiManager, &IphlpapiManager::impl_GetNetworkConnectivityHint>("GetNetworkConnectivityHint", 0, 4),
    row<IphlpapiManager, &IphlpapiManager::impl_ConvertInterfaceIndexToLuid>("ConvertInterfaceIndexToLuid", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_ConvertInterfaceLuidToIndex>("ConvertInterfaceLuidToIndex", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_ConvertInterfaceLuidToNameW>("ConvertInterfaceLuidToNameW", 0, 12),
    row<IphlpapiManager, &IphlpapiManager::impl_ConvertInterfaceNameToLuidW>("ConvertInterfaceNameToLuidW", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_ConvertInterfaceLuidToGuid>("ConvertInterfaceLuidToGuid", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_ConvertInterfaceGuidToLuid>("ConvertInterfaceGuidToLuid", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_GetCurrentThreadCompartmentId>("GetCurrentThreadCompartmentId", 0, 0),
    row<IphlpapiManager, &IphlpapiManager::impl_SetCurrentThreadCompartmentId>("SetCurrentThreadCompartmentId", 0, 4),
    row<IphlpapiManager, &IphlpapiManager::impl_GetIfEntry2>("GetIfEntry2", 0, 4),
    row<IphlpapiManager, &IphlpapiManager::impl_GetBestInterface>("GetBestInterface", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_GetBestInterfaceEx>("GetBestInterfaceEx", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_GetExtendedUdpTable>("GetExtendedUdpTable", 0, 24),
    row<IphlpapiManager, &IphlpapiManager::impl_GetIpInterfaceTable>("GetIpInterfaceTable", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_NotifyUnicastIpAddressChange>("NotifyUnicastIpAddressChange", 0, 20),
    row<IphlpapiManager, &IphlpapiManager::impl_GetBestRoute>("GetBestRoute", 0, 12),
    row<IphlpapiManager, &IphlpapiManager::impl_GetIpForwardTable2>("GetIpForwardTable2", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_if_nametoindex>("if_nametoindex", 0, 4),
    row<IphlpapiManager, &IphlpapiManager::impl_if_indextoname>("if_indextoname", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_GetIfTable2>("GetIfTable2", 0, 4),
    row<IphlpapiManager, &IphlpapiManager::impl_GetIfTable2Ex>("GetIfTable2Ex", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_GetInterfaceInfo>("GetInterfaceInfo", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_IpReleaseAddress>("IpReleaseAddress", 0, 4),
    row<IphlpapiManager, &IphlpapiManager::impl_IpRenewAddress>("IpRenewAddress", 0, 4),
    row<IphlpapiManager, &IphlpapiManager::impl_NotifyAddrChange>("NotifyAddrChange", 0, 8),
    row<IphlpapiManager, &IphlpapiManager::impl_NotifyRouteChange2>("NotifyRouteChange2", 0, 20),
    row<IphlpapiManager, &IphlpapiManager::impl_NotifyIpInterfaceChange>("NotifyIpInterfaceChange", 0, 20),
    row<IphlpapiManager, &IphlpapiManager::impl_CancelMibChangeNotify2>("CancelMibChangeNotify2", 0, 4),
    row<IphlpapiManager, &IphlpapiManager::impl_GetBestRoute2>("GetBestRoute2", 0, 28),
    row<IphlpapiManager, &IphlpapiManager::impl_CancelIPChangeNotify>("CancelIPChangeNotify", 0, 4),
    row<IphlpapiManager, &IphlpapiManager::impl_FreeMibTable>("FreeMibTable", 0, 4),
};
}  // namespace

/// What the return value of an export means, for the network call recorder.
static networking::NetResult iphlpapi_result(std::string_view name) {
    using enum networking::NetResult;
    if (name == "FreeMibTable" || name == "GetCurrentThreadCompartmentId") return None;
    if (name.starts_with("Icmp") || name.starts_with("if_") || name == "CancelIPChangeNotify") return Bool;
    return Status;
}

DllExports create_iphlpapi_thunks(IphlpapiManager& mgr) {
    DllExports exports;
    exports.entries.reserve(16);
    append_rows(exports, kIphlpapiExports, mgr);
    networking::record_calls(exports, "iphlpapi", &iphlpapi_result);
    return exports;
}

} // namespace vitreo::winapi::iphlpapi
