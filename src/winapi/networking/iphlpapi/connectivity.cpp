/// @file connectivity.cpp
/// @brief IP Helper routing and network connectivity queries.

#include "iphlpapi_internal.hpp"
#include "winapi/networking/host_routing.hpp"
#include "winapi/networking/route_state.hpp"

#include <limits>
#include <netinet/in.h>
#include <sys/sysctl.h>

namespace vitreo::winapi::inline iphlpapi {

namespace {

constexpr usize kSockaddrInetSize = 28;
constexpr usize kForwardRow2Size = 104;

std::optional<iphlp::NetAddress> to_net_address(const sockaddr_storage& address) {
    iphlp::NetAddress result;
    if (address.ss_family == AF_INET) {
        const auto& ipv4 = reinterpret_cast<const sockaddr_in&>(address);
        result.family = iphlp::kGuestAfInet;
        std::memcpy(result.bytes.data(), &ipv4.sin_addr, 4);
        return result;
    }
    if (address.ss_family == AF_INET6) {
        const auto& ipv6 = reinterpret_cast<const sockaddr_in6&>(address);
        result.family = iphlp::kGuestAfInet6;
        std::memcpy(result.bytes.data(), &ipv6.sin6_addr, 16);
        result.scope_id = ipv6.sin6_scope_id;
        return result;
    }
    return std::nullopt;
}

using SockaddrInetImage = std::array<u8, kSockaddrInetSize>;

SockaddrInetImage sockaddr_inet_image(const iphlp::NetAddress& address) {
    SockaddrInetImage image{};
    image[0] = static_cast<u8>(address.family);
    image[1] = static_cast<u8>(address.family >> 8);
    if (address.is_v4()) {
        std::memcpy(image.data() + 4, address.bytes.data(), 4);
    } else {
        std::memcpy(image.data() + 8, address.bytes.data(), 16);
        std::memcpy(image.data() + 24, &address.scope_id, 4);
    }
    return image;
}

void write_sockaddr_inet(Marshaler& m, GuestAddr at, const iphlp::NetAddress& address) {
    const auto image = sockaddr_inet_image(address);
    (void)m.memory().write_bytes(at, image.data(), image.size());
}

// Field order from SDK ipmib.h and netioapi.h, checked byte-for-byte
// against the Windows probe layouts by the IP Helper contract tests.
struct LegacyRouteImage {
    u32 destination;
    u32 mask;
    u32 policy;
    u32 next_hop;
    u32 index;
    u32 type;
    u32 protocol;
    u32 age;
    u32 next_hop_as;
    u32 metric;
    std::array<u32, 4> alternate_metrics;
};

struct ForwardRow2Image {
    u64 luid;
    u32 index;
    SockaddrInetImage destination;
    u8 prefix_length;
    std::array<u8, 3> prefix_padding{};
    SockaddrInetImage next_hop;
    u8 site_prefix_length;
    std::array<u8, 3> site_padding{};
    u32 valid_lifetime;
    u32 preferred_lifetime;
    u32 metric;
    u32 protocol;
    u8 loopback;
    u8 autoconfigure_address;
    u8 publish;
    u8 immortal;
    u32 age;
    u32 origin;
};

struct ForwardTable2Header {
    u32 count;
    u32 padding = 0;
};

static_assert(sizeof(LegacyRouteImage) == 56);
static_assert(sizeof(ForwardRow2Image) == kForwardRow2Size);
static_assert(sizeof(ForwardTable2Header) == alignof(ForwardRow2Image));

std::optional<LegacyRouteImage> legacy_route_image(const networking::RouteEntry& row) {
    const auto destination = to_net_address(row.destination);
    const auto next_hop = to_net_address(row.next_hop);
    if (!destination || !destination->is_v4() || !next_hop || !next_hop->is_v4() ||
        row.prefix_length > 32) {
        return std::nullopt;
    }
    const u32 mask = row.prefix_length == 0 ? 0 : ~u32{0} << (32 - row.prefix_length);
    return LegacyRouteImage{
        .destination = destination->v4_network_order(),
        .mask = htonl(mask),
        .policy = row.policy,
        .next_hop = next_hop->v4_network_order(),
        .index = row.index,
        .type = row.type,
        .protocol = row.protocol,
        .age = row.age,
        .next_hop_as = row.next_hop_as,
        .metric = row.legacy_metric,
        .alternate_metrics = row.alternate_metrics,
    };
}

std::optional<ForwardRow2Image> forward_row2_image(const networking::RouteEntry& row, u16 family) {
    const auto destination = to_net_address(row.destination);
    const auto next_hop = to_net_address(row.next_hop);
    if (!destination || !next_hop || destination->family != next_hop->family ||
        (family != 0 && destination->family != family) ||
        row.prefix_length > (destination->is_v4() ? 32 : 128)) {
        return std::nullopt;
    }
    return ForwardRow2Image{
        .luid = row.luid,
        .index = row.index,
        .destination = sockaddr_inet_image(*destination),
        .prefix_length = row.prefix_length,
        .next_hop = sockaddr_inet_image(*next_hop),
        .site_prefix_length = row.site_prefix_length,
        .valid_lifetime = row.valid_lifetime,
        .preferred_lifetime = row.preferred_lifetime,
        .metric = row.metric,
        .protocol = row.protocol,
        .loopback = row.loopback,
        .autoconfigure_address = row.autoconfigure_address,
        .publish = row.publish,
        .immortal = row.immortal,
        .age = row.age,
        .origin = row.origin,
    };
}

} // namespace

void IphlpapiManager::impl_GetBestRoute(Marshaler& m) {
    // MIB_IPFORWARDROW contains only 14 DWORDs in both Windows ABIs.
    // Layout and error paths: tools/oracle_probe/get_best_route_probe.c.
    const LegacyRouteImage empty_route{};
    const GuestAddr route = m.arg_ptr(2);
    if (!route || !m.memory().guest_can_write(route, sizeof(empty_route))) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }

    const u32 destination = static_cast<u32>(m.arg(0));
    const u32 source_address = static_cast<u32>(m.arg(1));
    auto& route_state = m_route_state ? *m_route_state : networking::host_route_state();
    using networking::RouteStatus;
    const auto result = route_state.query_best_ipv4_route(destination, source_address);

    if (result.status == RouteStatus::SourceNotFound) {
        winapi::set_last_error(NO_ERROR);
        m.set_return(ERROR_NOT_FOUND);
        return;
    }
    if (result.status == RouteStatus::SourceMismatch) {
        winapi::set_last_error(NO_ERROR);
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    if (result.status == RouteStatus::NoMemory) {
        m.set_return(ERROR_NOT_ENOUGH_MEMORY_CODE);
        return;
    }
    const auto image = result.status == RouteStatus::Complete
        ? legacy_route_image(result.row)
        : result.status == RouteStatus::NoRoutes ? std::optional{empty_route} : std::nullopt;
    if (!image) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED iphlpapi!GetBestRoute: unicast route metadata\n");
        });
        m.set_return(ERROR_NOT_SUPPORTED);
        return;
    }
    if (m.memory().write_bytes(route, reinterpret_cast<const u8*>(&*image), sizeof(*image)).is_err()) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    winapi::set_last_error(NO_ERROR);
    m.set_return(result.status == RouteStatus::NoRoutes ? ERROR_FILE_NOT_FOUND : NO_ERROR);
}

void IphlpapiManager::impl_GetIpForwardTable(Marshaler& m) {
    // DWORD GetIpForwardTable(PMIB_IPFORWARDTABLE, PULONG pdwSize, BOOL bOrder)
    // iphlp_legacy_probe GetIpForwardTable, forward, default_row.
    const GuestAddr table = m.arg_ptr(0), size_ptr = m.arg_ptr(1);
    const auto capacity = read_size(m, size_ptr);
    if (!capacity) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    using networking::RouteStatus;
    auto& route_state = m_route_state ? *m_route_state : networking::host_route_state();
    const auto routes = route_state.query_routes(iphlp::kGuestAfInet);
    if (routes.status == RouteStatus::NoRoutes ||
        (routes.status == RouteStatus::Complete && routes.rows.empty())) {
        m.set_return(ERROR_NO_DATA);  // Learn: no routes on this computer
        return;
    }
    std::vector<LegacyRouteImage> rows;
    if (routes.status == RouteStatus::Complete) {
        for (const auto& route : routes.rows) {
            auto image = legacy_route_image(route);
            if (!image) break;
            image->alternate_metrics.fill(0);
            rows.push_back(*image);
        }
    }
    if (rows.size() != routes.rows.size() || rows.empty()) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED iphlpapi!GetIpForwardTable: route metadata provider\n");
        });
        m.set_return(ERROR_NOT_SUPPORTED);
        return;
    }
    if (m.arg32(2) != 0) {
        // Learn: destination, protocol, multipath policy, next hop.
        const auto key = [](const LegacyRouteImage& row) {
            return std::array<u32, 4>{ntohl(row.destination), row.protocol, row.policy, ntohl(row.next_hop)};
        };
        std::ranges::stable_sort(rows, [&](const auto& a, const auto& b) { return key(a) < key(b); });
    }
    const u32 count = static_cast<u32>(rows.size());
    const u32 need = 4 + count * static_cast<u32>(sizeof(LegacyRouteImage));
    winapi::set_last_error(NO_ERROR);
    if (table == 0 || *capacity < need) {
        (void)m.write_u32(size_ptr, need);
        m.set_return(ERROR_INSUFFICIENT_BUFFER);
        return;
    }
    // On success the size stays as it was (size_is_buffer=1).
    const bool written =
        m.write_u32(table, count).is_ok() &&
        m.memory().write_bytes(table + 4, reinterpret_cast<const u8*>(rows.data()), need - 4).is_ok();
    m.set_return(written ? NO_ERROR : ERROR_INVALID_PARAMETER);
}

void IphlpapiManager::impl_GetIpForwardTable2(Marshaler& m) {
    const u16 family = static_cast<u16>(m.arg(0));
    const GuestAddr out = m.arg_ptr(1);
    const usize pointer_size = m.cpu_is_64bit() ? sizeof(u64) : sizeof(u32);
    if ((family != 0 && family != iphlp::kGuestAfInet && family != iphlp::kGuestAfInet6) ||
        !out || !m.memory().guest_can_write(out, pointer_size)) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }

    auto& route_state = m_route_state ? *m_route_state : networking::host_route_state();
    using networking::RouteStatus;
    const auto result = route_state.query_routes(family);
    if (result.status == RouteStatus::NoRoutes ||
        (result.status == RouteStatus::Complete && result.rows.empty())) {
        m.set_return(ERROR_NOT_FOUND);
        return;
    }
    const auto unsupported = [&m] {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED iphlpapi!GetIpForwardTable2: route metadata provider\n");
        });
        m.set_return(ERROR_NOT_SUPPORTED);
    };
    if (result.status == RouteStatus::Unavailable || result.status == RouteStatus::SourceNotFound ||
        result.status == RouteStatus::SourceMismatch) {
        unsupported();
        return;
    }
    if (result.status == RouteStatus::NoMemory || !m_heap ||
        result.rows.size() > std::numeric_limits<u32>::max() ||
        result.rows.size() > (std::numeric_limits<usize>::max() - sizeof(ForwardTable2Header)) /
                                 sizeof(ForwardRow2Image)) {
        m.set_return(ERROR_NOT_ENOUGH_MEMORY_CODE);
        return;
    }

    const u64 process_heap = m_heap->get_process_heap();
    const ForwardTable2Header header{static_cast<u32>(result.rows.size())};
    const usize size = sizeof(header) + sizeof(ForwardRow2Image) * result.rows.size();
    const GuestAddr table = m_heap->heap_alloc(process_heap, 0, size);
    if (!table || (!m.cpu_is_64bit() && table > std::numeric_limits<u32>::max())) {
        if (table) (void)m_heap->heap_free(process_heap, 0, table);
        m.set_return(ERROR_NOT_ENOUGH_MEMORY_CODE);
        return;
    }

    // The guest receives the pointer only after the full allocation is written.
    const auto write_failed = [&] {
        (void)m_heap->heap_free(process_heap, 0, table);
        m.set_return(ERROR_INVALID_PARAMETER);
    };
    if (m.memory().write_bytes(table, reinterpret_cast<const u8*>(&header), sizeof(header)).is_err()) {
        write_failed();
        return;
    }
    GuestAddr position = table + sizeof(header);
    for (const auto& route : result.rows) {
        const auto row = forward_row2_image(route, family);
        if (!row) {
            (void)m_heap->heap_free(process_heap, 0, table);
            unsupported();
            return;
        }
        if (m.memory().write_bytes(position, reinterpret_cast<const u8*>(&*row), sizeof(*row)).is_err()) {
            write_failed();
            return;
        }
        position += sizeof(*row);
    }
    if (m.write_ptr(out, table).is_err()) {
        write_failed();
        return;
    }
    winapi::set_last_error(NO_ERROR);
    m.set_return(NO_ERROR);
}

void IphlpapiManager::impl_GetNetworkConnectivityHint(Marshaler& m) {
    // nldef.h: level 3 is InternetAccess, 1 is None. Cost 1 is Unrestricted.
    const GuestAddr hint = m.arg_ptr(0);
    if (hint == 0) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    bool online = false;
    for (const auto& iface : iphlp::snapshot_host_interfaces(iphlp::SnapshotDetail::Identity).interfaces) {
        if (iface.loopback || iface.oper_status != kIfOperStatusUp) continue;
        for (const auto& u : iface.unicast)
            if (u.address.is_v4()) online = true;
    }
    const u32 level = online ? 3u : 1u;
    const u32 cost = online ? 1u : 0u;
    if (m.write_u32(hint, level).is_err() || m.write_u32(hint + 4, cost).is_err() ||
        m.write_u8(hint + 8, 0).is_err() || m.write_u8(hint + 9, 0).is_err() ||
        m.write_u8(hint + 10, 0).is_err()) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    ipc::ipc_log("GetNetworkConnectivityHint -> level=%u cost=%u", level, cost);
    m.set_return(NO_ERROR);
}

namespace {

constexpr u32 kErrorNetworkUnreachable = 1231;   // winerror.h

/// GetBestInterface's IPv4 route lookup: the Windows status, with @p index set
/// on NO_ERROR.
u32 best_interface_v4(u32 destination, u32& index) {
    // A multicast group (224.0.0.0/4) has no single best interface: Windows
    // reports index 0 (net_staples_probe bie v4 224.0.0.1).
    if ((destination & 0xF0u) == 0xE0u) {   // network order: first octet
        index = 0;
        return NO_ERROR;
    }
#ifdef __APPLE__
    ifaddrs* entries = nullptr;
    if (::getifaddrs(&entries) != 0) return kErrorCannotComplete;
    bool has_ipv4 = false;
    for (auto* entry = entries; entry; entry = entry->ifa_next) {
        if (entry->ifa_addr && entry->ifa_addr->sa_family == AF_INET) { has_ipv4 = true; break; }
    }
    ::freeifaddrs(entries);
    if (!has_ipv4) return ERROR_NOT_SUPPORTED;
    // Ask the kernel routing table, including host routes, default routes and
    // scoped interface routes. Selecting the first configured IPv4 address is
    // not a route lookup. RTM_GET never transmits an IP packet.
    const int fd = ::socket(PF_ROUTE, SOCK_RAW, AF_INET);
    if (fd < 0) return errno == EAFNOSUPPORT ? ERROR_NOT_SUPPORTED : kErrorCannotComplete;
    struct RouteSocket {
        int fd;
        ~RouteSocket() { ::close(fd); }
    } socket_owner{fd};
    timeval timeout{1, 0};
    if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) {
        return kErrorCannotComplete; // ERROR_CAN_NOT_COMPLETE (winerror.h)
    }
    struct {
        rt_msghdr header;
        sockaddr_in destination;
    } request{};
    request.header.rtm_msglen = sizeof(request);
    request.header.rtm_version = RTM_VERSION;
    request.header.rtm_type = RTM_GET;
    request.header.rtm_addrs = RTA_DST;
    request.header.rtm_seq = 1;
    request.header.rtm_pid = ::getpid();
    request.destination.sin_len = sizeof(sockaddr_in);
    request.destination.sin_family = AF_INET;
    request.destination.sin_addr.s_addr = destination;
    if (::write(fd, &request, sizeof(request)) != sizeof(request)) return kErrorCannotComplete;
    // A private socket and kernel PID/sequence filtering prevent concurrent
    // callers or routing broadcasts from satisfying the wrong request.
    for (;;) {
        alignas(rt_msghdr) std::array<u8, 4096> response{};
        const auto count = ::read(fd, response.data(), response.size());
        if (count < static_cast<ssize_t>(sizeof(rt_msghdr))) return kErrorCannotComplete;
        const auto* header = reinterpret_cast<const rt_msghdr*>(response.data());
        if (header->rtm_version != RTM_VERSION || header->rtm_type != RTM_GET ||
            header->rtm_pid != request.header.rtm_pid || header->rtm_seq != 1) continue;
        if (header->rtm_errno != 0 || header->rtm_index == 0) return kErrorCannotComplete;
        index = header->rtm_index;
        return NO_ERROR;
    }
#else
    (void)destination;
    (void)index;
    static std::once_flag once;
    std::call_once(once, [] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED iphlpapi!GetBestInterface: host routing table backend\n");
    });
    return ERROR_NOT_SUPPORTED;
#endif
}

}  // namespace

void IphlpapiManager::impl_GetBestInterface(Marshaler& m) {
    // DWORD GetBestInterface(IPAddr dwDestAddr, PDWORD pdwBestIfIndex)
    const u32 destination = static_cast<u32>(m.arg(0));
    const GuestAddr out = m.arg_ptr(1);
    if (!out || !m.memory().guest_can_write(out, sizeof(u32))) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    u32 index = 0;
    const u32 status = best_interface_v4(destination, index);
    if (status != NO_ERROR) {
        m.set_return(status);
        return;
    }
    winapi::set_last_error(NO_ERROR);
    m.set_return(m.write_u32(out, index).is_ok() ? NO_ERROR : ERROR_INVALID_PARAMETER);
}

// -----------------------------------------------------------------------------
// GetBestInterfaceEx
// -----------------------------------------------------------------------------
//
// DWORD GetBestInterfaceEx(sockaddr* pDestAddr, PDWORD pdwBestIfIndex).
// Learn documents the signature only; the rest is
// tools/oracle_probe/net_staples_probe ("GetBestInterfaceEx", x86 = x64):
//   - NULL pDestAddr or pdwBestIfIndex, or a family other than AF_INET /
//     AF_INET6: ERROR_INVALID_PARAMETER, index untouched, last error kept.
//   - AF_INET is GetBestInterface on sin_addr (identical result and index).
//   - AF_INET6: the route lookup; no route is ERROR_NETWORK_UNREACHABLE and
//     the unspecified address (::) ERROR_NOT_FOUND, index untouched.
//   - A multicast destination (224.0.0.0/4, ff00::/8) has no single best
//     interface: NO_ERROR with index 0.
//   - Success clears the last error.

void IphlpapiManager::impl_GetBestInterfaceEx(Marshaler& m) {
    const GuestAddr destination_ptr = m.arg_ptr(0);
    const GuestAddr out = m.arg_ptr(1);
    if (destination_ptr == 0 || out == 0 || !m.memory().guest_can_write(out, sizeof(u32))) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    const u16 family = m.memory().read_u16(destination_ptr).value_or(0);
    if (family == iphlp::kGuestAfInet) {
        const u32 address = m.memory().read_u32(destination_ptr + 4).value_or(0);
        u32 index = 0;
        const u32 status = best_interface_v4(address, index);
        if (status != NO_ERROR) {
            m.set_return(status);
            return;
        }
        winapi::set_last_error(NO_ERROR);
        m.set_return(m.write_u32(out, index).is_ok() ? NO_ERROR : ERROR_INVALID_PARAMETER);
        return;
    }
    if (family != iphlp::kGuestAfInet6) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    sockaddr_storage destination{};
    auto& ipv6 = reinterpret_cast<sockaddr_in6&>(destination);
    ipv6.sin6_family = AF_INET6;
#ifdef __APPLE__
    ipv6.sin6_len = sizeof(ipv6);
#endif
    (void)m.memory().read_bytes(destination_ptr + 8, reinterpret_cast<u8*>(&ipv6.sin6_addr),
                                sizeof(ipv6.sin6_addr));
    ipv6.sin6_scope_id = m.memory().read_u32(destination_ptr + 24).value_or(0);
    const u8* bytes = reinterpret_cast<const u8*>(&ipv6.sin6_addr);
    if (bytes[0] == 0xFF) {
        winapi::set_last_error(NO_ERROR);
        m.set_return(m.write_u32(out, 0).is_ok() ? NO_ERROR : ERROR_INVALID_PARAMETER);
        return;
    }
    if (std::all_of(bytes, bytes + 16, [](u8 b) { return b == 0; })) {
        m.set_return(ERROR_NOT_FOUND);
        return;
    }
    const auto snapshot = iphlp::snapshot_host_interfaces(iphlp::SnapshotDetail::Identity);
    const bool stack_present = std::any_of(
        snapshot.interfaces.begin(), snapshot.interfaces.end(), [](const auto& iface) {
            return std::any_of(iface.unicast.begin(), iface.unicast.end(),
                               [](const auto& u) { return u.address.family == iphlp::kGuestAfInet6; });
        });
    if (!stack_present) {
        m.set_return(ERROR_NOT_SUPPORTED);
        return;
    }
    bool no_route = false;
    const auto route = networking::lookup_route(destination, 0, no_route);
    if (!route || route->index == 0) {
        m.set_return(no_route || route ? kErrorNetworkUnreachable : kErrorCannotComplete);
        return;
    }
    winapi::set_last_error(NO_ERROR);
    m.set_return(m.write_u32(out, route->index).is_ok() ? NO_ERROR : ERROR_INVALID_PARAMETER);
}

// -----------------------------------------------------------------------------
// GetBestRoute2
// -----------------------------------------------------------------------------
//
// Learn (netioapi.h) plus tools/oracle_probe/netio_notify_route_probe
// (x86 = x64):
//   - NULL DestinationAddress, BestRoute or BestSourceAddress, or a destination
//     family other than AF_INET/AF_INET6: ERROR_INVALID_PARAMETER, outputs
//     untouched.
//   - A non-zero InterfaceLuid selects the interface, else a non-zero
//     InterfaceIndex; both zero (or a NULL LUID) means any interface. An
//     unknown interface is ERROR_FILE_NOT_FOUND and no route is
//     ERROR_NETWORK_UNREACHABLE; both write the outputs (zeroed here).
//   - No stack for the destination family: ERROR_NOT_SUPPORTED.
//   - MIB_IPFORWARD_ROW2 is 104 bytes and SOCKADDR_INET 28 on both bitnesses.
//     A gateway route reports Protocol MIB_IPPROTO_NETMGMT, Immortal 1 and
//     Metric 0; an on-link or host route MIB_IPPROTO_LOCAL, Immortal 0 and a
//     non-zero metric; both AutoconfigureAddress 1, Publish 0, Origin
//     NlroManual, a non-zero Age. Route lifetimes are host DHCP/RA state
//     Windows keeps and macOS does not; they are reported as infinite.

namespace {

constexpr u32 kMibIpprotoLocal = 2;
constexpr u32 kMibIpprotoNetmgmt = 3;
constexpr u32 kRouteMetricOnLink = 256;   // Windows' default route metric for system routes

u32 seconds_since_boot() {
    timeval boot{};
    usize size = sizeof(boot);
    int mib[2] = {CTL_KERN, KERN_BOOTTIME};
    if (::sysctl(mib, 2, &boot, &size, nullptr, 0) != 0) return 1;
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const i64 elapsed =
        std::chrono::duration_cast<std::chrono::seconds>(now).count() - boot.tv_sec;
    return elapsed > 0 ? static_cast<u32>(elapsed) : 1;
}

}  // namespace

void IphlpapiManager::impl_GetBestRoute2(Marshaler& m) {
    const GuestAddr luid_ptr = m.arg_ptr(0);
    const u32 interface_index = static_cast<u32>(m.arg(1));
    const GuestAddr source_ptr = m.arg_ptr(2);
    const GuestAddr destination_ptr = m.arg_ptr(3);
    // m.arg(4): AddressSortOptions, "not currently used" (Learn).
    const GuestAddr route_ptr = m.arg_ptr(5);
    const GuestAddr best_source_ptr = m.arg_ptr(6);
    (void)source_ptr;
    if (destination_ptr == 0 || route_ptr == 0 || best_source_ptr == 0 ||
        !m.memory().guest_can_write(route_ptr, kForwardRow2Size) ||
        !m.memory().guest_can_write(best_source_ptr, kSockaddrInetSize)) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    const u16 family = m.memory().read_u16(destination_ptr).value_or(0);
    sockaddr_storage destination{};
    if (family == iphlp::kGuestAfInet) {
        auto& ipv4 = reinterpret_cast<sockaddr_in&>(destination);
        ipv4.sin_family = AF_INET;
#ifdef __APPLE__
        ipv4.sin_len = sizeof(ipv4);
#endif
        (void)m.memory().read_bytes(destination_ptr + 4, reinterpret_cast<u8*>(&ipv4.sin_addr),
                                    sizeof(ipv4.sin_addr));
    } else if (family == iphlp::kGuestAfInet6) {
        auto& ipv6 = reinterpret_cast<sockaddr_in6&>(destination);
        ipv6.sin6_family = AF_INET6;
#ifdef __APPLE__
        ipv6.sin6_len = sizeof(ipv6);
#endif
        (void)m.memory().read_bytes(destination_ptr + 8, reinterpret_cast<u8*>(&ipv6.sin6_addr),
                                    sizeof(ipv6.sin6_addr));
        ipv6.sin6_scope_id = m.memory().read_u32(destination_ptr + 24).value_or(0);
    } else {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }

    // From here on Windows writes the outputs even when it fails.
    const std::array<u8, kForwardRow2Size> zero_row{};
    (void)m.memory().write_bytes(route_ptr, zero_row.data(), zero_row.size());
    (void)m.memory().write_bytes(best_source_ptr, zero_row.data(), kSockaddrInetSize);

    const auto snapshot = iphlp::snapshot_host_interfaces(iphlp::SnapshotDetail::Identity);
    const u64 luid = luid_ptr ? m.memory().read_u64(luid_ptr).value_or(0) : 0;
    const iphlp::HostInterface* scope = nullptr;
    if (luid != 0) {
        scope = snapshot.by_luid(luid);
        if (!scope) { m.set_return(ERROR_FILE_NOT_FOUND); return; }
    } else if (interface_index != 0) {
        scope = snapshot.by_index(interface_index);
        if (!scope) { m.set_return(ERROR_FILE_NOT_FOUND); return; }
    }
    const bool stack_present = std::any_of(
        snapshot.interfaces.begin(), snapshot.interfaces.end(), [&](const auto& iface) {
            return std::any_of(iface.unicast.begin(), iface.unicast.end(),
                               [&](const auto& u) { return u.address.family == family; });
        });
    if (!stack_present) {
        m.set_return(ERROR_NOT_SUPPORTED);
        return;
    }

    bool no_route = false;
    const auto route = networking::lookup_route(destination, scope ? scope->index : 0, no_route);
    if (!route) {
        m.set_return(no_route ? kErrorNetworkUnreachable : kErrorCannotComplete);
        return;
    }
    const iphlp::HostInterface* outgoing = snapshot.by_index(route->index);
    const auto gateway = to_net_address(route->gateway);
    const auto source = to_net_address(route->source);
    const bool via_gateway = gateway.has_value();
    const bool loopback = (outgoing && outgoing->loopback) || route->local;

    // DestinationPrefix holds the network address under its prefix length.
    iphlp::NetAddress prefix = to_net_address(route->destination).value_or(iphlp::NetAddress{family});
    for (usize bit = route->prefix_length; bit < (prefix.is_v4() ? 32u : 128u); ++bit) {
        prefix.bytes[bit / 8] &= static_cast<u8>(~(0x80u >> (bit % 8)));
    }
    const iphlp::NetAddress next_hop = gateway.value_or(iphlp::NetAddress{family});

    std::array<u8, kForwardRow2Size> row{};
    const auto put32 = [&row](usize at, u32 value) { std::memcpy(row.data() + at, &value, 4); };
    const u64 route_luid = outgoing ? outgoing->luid : 0;
    std::memcpy(row.data() + 0, &route_luid, 8);
    put32(8, route->index);
    (void)m.memory().write_bytes(route_ptr, row.data(), row.size());
    write_sockaddr_inet(m, route_ptr + 12, prefix);
    (void)m.memory().write_u8(route_ptr + 40, route->prefix_length);
    write_sockaddr_inet(m, route_ptr + 44, next_hop);
    (void)m.memory().write_u8(route_ptr + 72, 0);                       // SitePrefixLength
    (void)m.memory().write_u32(route_ptr + 76, 0xFFFFFFFFu);            // ValidLifetime
    (void)m.memory().write_u32(route_ptr + 80, 0xFFFFFFFFu);            // PreferredLifetime
    (void)m.memory().write_u32(route_ptr + 84, via_gateway ? 0 : kRouteMetricOnLink);
    (void)m.memory().write_u32(route_ptr + 88,
                               via_gateway ? kMibIpprotoNetmgmt : kMibIpprotoLocal);
    (void)m.memory().write_u8(route_ptr + 92, loopback ? 1 : 0);        // Loopback
    (void)m.memory().write_u8(route_ptr + 93, 1);                       // AutoconfigureAddress
    (void)m.memory().write_u8(route_ptr + 94, 0);                       // Publish
    (void)m.memory().write_u8(route_ptr + 95, via_gateway ? 1 : 0);     // Immortal
    (void)m.memory().write_u32(route_ptr + 96, seconds_since_boot());   // Age
    (void)m.memory().write_u32(route_ptr + 100, 0);                     // NlroManual

    iphlp::NetAddress best_source;
    best_source.family = family;
    if (source && source->family == family) {
        best_source = *source;
    } else if (outgoing) {
        // RTM_GET may omit RTA_IFA. Use the same source selection as Winsock
        // and accept it only when it belongs to the selected route interface.
        const socklen_t length = family == iphlp::kGuestAfInet
            ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
        sockaddr_storage local{};
        const bool selected = (!scope || outgoing->index == scope->index) &&
            networking::select_datagram_source(destination, length, local) == 0;
        const auto preferred = selected ? to_net_address(local) : std::nullopt;
        const iphlp::NetAddress* first = nullptr;
        for (const auto& u : outgoing->unicast) {
            if (u.address.family != family) continue;
            if (!first) first = &u.address;
            if (preferred && preferred->family == family && u.address.bytes == preferred->bytes &&
                (preferred->scope_id == 0 || u.address.scope_id == preferred->scope_id)) {
                first = &u.address;
                break;
            }
        }
        if (first) best_source = *first;
    }
    write_sockaddr_inet(m, best_source_ptr, best_source);
    m.set_return(NO_ERROR);
}

} // namespace vitreo::winapi::iphlpapi
