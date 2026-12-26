// SPDX-License-Identifier: LGPL-2.1-only
#include "host_routing.hpp"
#include "ipc/shared_memory.hpp"
#include "ipc/ipc_gate.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <ifaddrs.h>
#include <limits>
#include <memory>
#include <net/if.h>
#include <new>
#include <string>
#include <netinet/in.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <net/if_dl.h>
#include <net/route.h>
#include <sys/sysctl.h>
#endif

namespace vitreo::winapi::networking {
namespace {

struct ScopedSocket {
    int fd;
    ~ScopedSocket() { ::close(fd); }
};

struct LoopbackRoute {
    u32 network;
    u8 prefix_length;
    u32 probe;
};

constexpr u32 kLoopbackNetwork = 0x7F000000u;
constexpr u32 kLoopbackNetmask = 0xFF000000u;
constexpr std::array kLoopbackRoutes{
    LoopbackRoute{INADDR_LOOPBACK, 32, INADDR_LOOPBACK},
    LoopbackRoute{kLoopbackNetwork, 8, kLoopbackNetwork + 2},
};
constexpr char kLoopbackAdmissionName[] = "routing-state:ipv4-loopback-continuous-v1";
constexpr usize kLoopbackAdmissionSize = kLoopbackRoutes.size() * sizeof(u64);

// One indivisible word per route: a native route interface index (u16 in
// rt_msghdr) and the monotonic admission time in milliseconds. A zero word is
// unadmitted. No intermediate publication can be stranded by process death.
constexpr unsigned kAdmissionTimeBits = 48;
constexpr u64 kAdmissionTimeMask = (u64{1} << kAdmissionTimeBits) - 1;
static_assert(std::atomic_ref<u64>::is_always_lock_free);

u64 monotonic_millis() {
#ifdef __APPLE__
    // Apple's continuous clock is shared by processes and includes suspend.
    return ::clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1'000'000;
#else
    return 0;
#endif
}

sockaddr_storage ipv4_address(u32 network_order) {
    sockaddr_storage address{};
    auto& ipv4 = reinterpret_cast<sockaddr_in&>(address);
    ipv4.sin_family = AF_INET;
    ipv4.sin_addr.s_addr = network_order;
    return address;
}

bool matches_loopback(const HostRoute& native, u32 index, const LoopbackRoute& expected) {
    if (native.index != index || !native.usable || native.via_gateway ||
        native.interface_scoped ||
        native.destination.ss_family != AF_INET || native.prefix_length != expected.prefix_length ||
        (expected.prefix_length == 32 && !native.local)) {
        return false;
    }
    const auto& ipv4 = reinterpret_cast<const sockaddr_in&>(native.destination);
    return ipv4.sin_addr.s_addr == htonl(expected.network);
}

u32 ipv4_network_order(const sockaddr_storage& address) {
    return reinterpret_cast<const sockaddr_in&>(address).sin_addr.s_addr;
}

bool matches_projected_ipv4(const HostRoute& native, const RouteEntry& row,
                            Ipv4RouteBacking backing) {
    if (!native.usable || native.neighbor_cache ||
        (native.local && backing != Ipv4RouteBacking::LocalAddress) ||
        native.multicast != (backing == Ipv4RouteBacking::Multicast) ||
        native.destination.ss_family != AF_INET || row.destination.ss_family != AF_INET ||
        row.next_hop.ss_family != AF_INET || native.index != row.index ||
        native.prefix_length != row.prefix_length ||
        ipv4_network_order(native.destination) != ipv4_network_order(row.destination)) {
        return false;
    }
    const u32 hop = ipv4_network_order(row.next_hop);
    if (hop == INADDR_ANY) return !native.via_gateway;
    return native.via_gateway && native.gateway.ss_family == AF_INET &&
           ipv4_network_order(native.gateway) == hop;
}

bool source_matches_interface(const ifaddrs* interfaces, u32 source, u32 index) {
    if (source == 0) return true;
    for (const auto* entry = interfaces; entry; entry = entry->ifa_next) {
        if (!entry->ifa_addr || entry->ifa_addr->sa_family != AF_INET ||
            reinterpret_cast<const sockaddr_in*>(entry->ifa_addr)->sin_addr.s_addr != source) {
            continue;
        }
        if (index == 0 || (entry->ifa_name && ::if_nametoindex(entry->ifa_name) == index)) {
            return true;
        }
    }
    return false;
}

bool route_lease_current(i64 lease_expires) {
    if (lease_expires == 0) return true;
    const i64 now = ::time(nullptr);
    return now >= 0 && now < lease_expires;
}

class HostRouteState final : public RouteState {
public:
    explicit HostRouteState(Ipv6RouteDescription ipv6 = {}) : m_ipv6(std::move(ipv6)) {}
    ~HostRouteState() override;
    void admit_capsule_loopback();
    void admit_projected_ipv4(std::span<const Ipv4RouteAdmission> routes);
    RouteTableResult query_routes(u16 family) override;
    BestRouteResult query_best_ipv4_route(u32 destination, u32 source) override;

private:
    std::optional<RouteEntry> admitted_ipv4_loopback(const HostRoute& route, usize candidate) const;
    std::optional<RouteEntry> admitted_projected_ipv4(const HostRoute& route) const;
    bool has_admitted_dhcp_default(const RouteEntry& companion, i64 lease_expires) const;

    struct ProjectedRoute {
        RouteEntry row;
        std::shared_ptr<ipc::SharedMemory> shared;
        u64 admitted_millis;
        i64 lease_expires;
        bool interface_scoped;
        Ipv4RouteBacking backing;
    };

    std::vector<ProjectedRoute> m_projected_routes;
    Ipv6RouteDescription m_ipv6;
    std::shared_ptr<ipc::SharedMemory> m_loopback_shared;
    u64* m_loopback_admissions = nullptr;
    u32 m_loopback_index = 0;
};

#ifdef __APPLE__
// XNU rtsock.c packs sockaddr slots on four-byte boundaries. A dump rounds
// every slot, including a zero-length mask. The routing socket may omit final
// padding, so only its last slot can end before the rounded size.
template <typename Header>
std::optional<HostRouteMessage> decode_route_message(
    std::span<const u8> bytes, bool allow_unpadded_end) {
    if (bytes.size() < sizeof(Header)) return std::nullopt;
    Header header;
    std::memcpy(&header, bytes.data(), sizeof(header));
    const u32 addrs = static_cast<u32>(header.rtm_addrs);
    if (header.rtm_msglen < sizeof(Header) || header.rtm_msglen > bytes.size() ||
        (addrs & ~((1u << RTAX_MAX) - 1)) != 0 || (addrs & RTA_DST) == 0) {
        return std::nullopt;
    }
    std::array<std::span<const u8>, RTAX_MAX> addresses{};
    auto payload = bytes.subspan(sizeof(Header), header.rtm_msglen - sizeof(Header));
    for (usize i = 0; i < RTAX_MAX; ++i) {
        if ((addrs & (1u << i)) == 0) continue;
        if (payload.empty()) return std::nullopt;
        const usize length = payload.front();
        if (length == 1 || length > payload.size()) return std::nullopt;
        const usize rounded = length == 0 ? sizeof(u32) : (length + 3) & ~usize{3};
        if (rounded > payload.size() &&
            (!allow_unpadded_end || (addrs >> (i + 1)) != 0 || length != payload.size())) {
            return std::nullopt;
        }
        addresses[i] = payload.first(length);
        payload = payload.subspan(std::min(rounded, payload.size()));
    }
    if (!payload.empty() || addresses[RTAX_DST].size() < 2) return std::nullopt;

    const auto copy_ip_address = [](std::span<const u8> address) {
        sockaddr_storage result{};
        if (address.size() < 2) return result;
        if (address[1] == AF_INET && address.size() >= offsetof(sockaddr_in, sin_zero)) {
            const usize count = std::min(address.size(), sizeof(sockaddr_in));
            std::memcpy(&result, address.data(), count);
            result.ss_len = sizeof(sockaddr_in);
        } else if (address[1] == AF_INET6 &&
                   (address.size() == offsetof(sockaddr_in6, sin6_scope_id) ||
                    address.size() >= sizeof(sockaddr_in6))) {
            const usize count = std::min(address.size(), sizeof(sockaddr_in6));
            std::memcpy(&result, address.data(), count);
            result.ss_len = sizeof(sockaddr_in6);
        }
        return result;
    };

    HostRoute route;
    route.index = header.rtm_index;
    route.local = (header.rtm_flags & RTF_LOCAL) != 0;
    route.multicast = (header.rtm_flags & RTF_MULTICAST) != 0;
    route.expires_at = header.rtm_rmx.rmx_expire;
    route.defunct = (header.rtm_flags & (RTF_CONDEMNED | RTF_DEAD)) != 0;
    route.usable = !route.defunct &&
        (header.rtm_flags & (RTF_UP | RTF_REJECT | RTF_BLACKHOLE)) == RTF_UP;
    route.via_gateway = (header.rtm_flags & RTF_GATEWAY) != 0;
    route.interface_scoped = (header.rtm_flags & RTF_IFSCOPE) != 0;
    const auto gateway = addresses[RTAX_GATEWAY];
    route.neighbor_cache = (header.rtm_flags & RTF_LLINFO) != 0 &&
                           gateway.size() >= 2 && gateway[1] == AF_LINK;
    const int family = addresses[RTAX_DST][1];
    if (family != AF_INET && family != AF_INET6) {
        return HostRouteMessage{route, header.rtm_msglen};
    }

    route.destination = copy_ip_address(addresses[RTAX_DST]);
    if (route.destination.ss_family != family) return std::nullopt;
    const bool ipv4 = family == AF_INET;
    const usize width = ipv4 ? 4 : 16;
    if ((header.rtm_flags & RTF_HOST) != 0 || (addrs & RTA_NETMASK) == 0) {
        route.prefix_length = static_cast<u8>(width * 8);
    } else {
        const auto mask = addresses[RTAX_NETMASK];
        const usize offset = ipv4 ? offsetof(sockaddr_in, sin_addr)
                                 : offsetof(sockaddr_in6, sin6_addr);
        // A radix netmask is a compact pseudo-sockaddr, and its second byte
        // need not be an address family. Interpret it using RTAX_DST instead.
        bool ended = false;
        for (usize i = 0; i < width && offset + i < mask.size(); ++i) {
            const u8 byte = mask[offset + i];
            const int high_bits = std::countl_one(byte);
            if ((ended && byte != 0) || byte != static_cast<u8>(0xFFu << (8 - high_bits))) {
                return std::nullopt;
            }
            route.prefix_length += static_cast<u8>(high_bits);
            ended |= high_bits < 8;
        }
    }

    if (route.via_gateway) route.gateway = copy_ip_address(gateway);
    if constexpr (requires { header.rtm_parentflags; }) {
        // XNU RTM_RESOLVE derives a host cache entry from a cloning gateway
        // parent. It marks the child WASCLONED and removes STATIC. The dump
        // exposes the actual parent flags, unlike an RTM_GET reply.
        constexpr int child_flags = RTF_UP | RTF_HOST | RTF_GATEWAY | RTF_WASCLONED;
        constexpr int independently_configured =
            RTF_STATIC | RTF_DYNAMIC | RTF_MODIFIED | RTF_PINNED | RTF_LOCAL |
            RTF_BROADCAST | RTF_MULTICAST | RTF_PROXY | RTF_XRESOLVE;
        constexpr int parent_flags = RTF_UP | RTF_GATEWAY;
        const bool from_cloning_parent = route.usable &&
            (header.rtm_flags & independently_configured) == 0 &&
            (header.rtm_parentflags & RTF_UP) != 0 &&
            (header.rtm_parentflags & (RTF_CLONING | RTF_PRCLONING)) != 0 &&
            (header.rtm_parentflags & (RTF_CONDEMNED | RTF_DEAD | RTF_REJECT | RTF_BLACKHOLE)) == 0;
        route.derived_gateway_cache = from_cloning_parent && route.gateway.ss_family == family &&
            (header.rtm_flags & child_flags) == child_flags &&
            (header.rtm_parentflags & parent_flags) == parent_flags;
        // On a point-to-point link and on the loopback interface XNU can clone
        // an on-link host route without RTF_LLINFO, using an IP address as the
        // internal gateway. The IPv4 loopback parent has no scope.
        constexpr int direct_child = RTF_UP | RTF_HOST | RTF_WASCLONED | RTF_IFSCOPE;
        const int parent = header.rtm_parentflags & (RTF_GATEWAY | RTF_HOST | RTF_IFSCOPE);
        route.derived_direct_cache = from_cloning_parent && !route.via_gateway &&
            gateway.size() >= 2 && gateway[1] == family &&
            (header.rtm_flags & direct_child) == direct_child &&
            (parent == RTF_IFSCOPE || (ipv4 && parent == 0));
    }
    route.source = copy_ip_address(addresses[RTAX_IFA]);
    return HostRouteMessage{route, header.rtm_msglen};
}
#endif

} // namespace

std::optional<HostRouteMessage> decode_host_route_message(std::span<const u8> bytes) {
#ifdef __APPLE__
    constexpr usize version_offset = offsetof(rt_msghdr, rtm_version);
    constexpr usize type_offset = offsetof(rt_msghdr, rtm_type);
    static_assert(version_offset == offsetof(rt_msghdr2, rtm_version));
    static_assert(type_offset == offsetof(rt_msghdr2, rtm_type));
    if (bytes.size() <= type_offset || bytes[version_offset] != RTM_VERSION) {
        return std::nullopt;
    }
    if (bytes[type_offset] == RTM_GET) return decode_route_message<rt_msghdr>(bytes, true);
    if (bytes[type_offset] == RTM_GET2) return decode_route_message<rt_msghdr2>(bytes, false);
#else
    (void)bytes;
#endif
    return std::nullopt;
}

namespace {

struct NativeRouteDump {
    RouteStatus status = RouteStatus::Unavailable;
    std::unique_ptr<u8[]> bytes;
    usize length = 0;
};

int native_route_family(u16 family) {
    switch (family) {
    case 0: return AF_UNSPEC;
    case 2: return AF_INET;
    case 23: return AF_INET6;
    default: return -1;
    }
}

NativeRouteDump read_route_dump(u16 family) {
#ifdef __APPLE__
    const int host_family = native_route_family(family);
    if (host_family < 0) return {};
    int mib[] = {CTL_NET, PF_ROUTE, 0, host_family, NET_RT_DUMP2, 0};
    for (int attempt = 0; attempt < 4; ++attempt) {
        usize capacity = 0;
        if (::sysctl(mib, std::size(mib), nullptr, &capacity, nullptr, 0) != 0) {
            return {errno == ENOMEM ? RouteStatus::NoMemory : RouteStatus::Unavailable, {}};
        }
        if (capacity == 0) return {RouteStatus::NoRoutes, {}};
        std::unique_ptr<u8[]> dump(new (std::nothrow) u8[capacity]);
        if (!dump) return {RouteStatus::NoMemory, {}};
        usize length = capacity;
        if (::sysctl(mib, std::size(mib), dump.get(), &length, nullptr, 0) != 0) {
            if (errno == ENOMEM) continue; // The table grew between sysctl calls.
            return {};
        }
        if (length > capacity) return {};
        return {RouteStatus::Complete, std::move(dump), length};
    }
    return {RouteStatus::NoMemory, {}};
#else
    (void)family;
    return {};
#endif
}

template <typename Visitor>
bool for_each_inventory_route(std::span<const u8> bytes, u16 family, const Visitor& visitor) {
#ifdef __APPLE__
    const int host_family = native_route_family(family);
    if (host_family < 0) return false;
    while (!bytes.empty()) {
        constexpr usize type_offset = offsetof(rt_msghdr2, rtm_type);
        if (bytes.size() <= type_offset || bytes[type_offset] != RTM_GET2) return false;
        const auto decoded = decode_host_route_message(bytes);
        if (!decoded) return false;
        bytes = bytes.subspan(decoded->length);
        const auto& route = decoded->route;
        const int route_family = route.destination.ss_family;
        if ((route_family != AF_INET && route_family != AF_INET6) ||
            (host_family != AF_UNSPEC && route_family != host_family)) continue;
        visitor(route);
    }
    return true;
#else
    (void)bytes; (void)family; (void)visitor;
    return false;
#endif
}

} // namespace

HostRouteInventory read_host_route_inventory(u16 family) {
    const auto dump = read_route_dump(family);
    if (dump.status != RouteStatus::Complete) return {dump.status, {}};
    std::vector<HostRoute> routes;
    if (!for_each_inventory_route({dump.bytes.get(), dump.length}, family,
                                  [&](const HostRoute& route) { routes.push_back(route); })) {
        return {};
    }
    if (routes.empty()) return {RouteStatus::NoRoutes, {}};
    return {RouteStatus::Complete, std::move(routes)};
}

RouteTableResult resolve_host_route_inventory(
    std::span<const u8> bytes, u16 family,
    const std::function<std::optional<RouteEntry>(const HostRoute&)>& describe) {
    usize admitted = 0;
    usize unknown = 0;
    usize neighbors = 0;
    usize gateway_cache = 0;
    usize direct_cache = 0;
    std::vector<RouteEntry> rows;
    const bool complete_dump = for_each_inventory_route(bytes, family, [&](const HostRoute& route) {
        if (route.defunct) return;
        if (route.neighbor_cache) {
            ++neighbors;
            return;
        }
        if (route.derived_gateway_cache) {
            ++gateway_cache;
            return;
        }
        if (route.derived_direct_cache) {
            ++direct_cache;
            return;
        }
        if (auto verified = describe(route)) {
            ++admitted;
            if (unknown == 0) rows.push_back(std::move(*verified));
        } else {
            ++unknown;
            ipc::ipc_log("unrepresented route host_family=%u interface=%u prefix=%u gateway=%d local=%d scoped=%d multicast=%d",
                         static_cast<unsigned>(route.destination.ss_family), route.index,
                         static_cast<unsigned>(route.prefix_length), route.via_gateway,
                         route.local, route.interface_scoped, route.multicast);
        }
    });
    if (!complete_dump) return {};
    ipc::ipc_log("route inventory family=%u admitted=%zu unknown=%zu neighbor_cache=%zu gateway_cache=%zu direct_cache=%zu",
                 static_cast<unsigned>(family), admitted, unknown, neighbors, gateway_cache, direct_cache);
    if (unknown != 0) return {};
    if (rows.empty()) return {RouteStatus::NoRoutes, {}};
    return {RouteStatus::Complete, std::move(rows)};
}

RouteState& host_route_state() {
    static HostRouteState state;
    return state;
}

std::unique_ptr<RouteState> open_capsule_route_state(
    std::span<const Ipv4RouteAdmission> routes, Ipv6RouteDescription ipv6) {
    auto state = std::make_unique<HostRouteState>(std::move(ipv6));
    state->admit_capsule_loopback();
    state->admit_projected_ipv4(routes);
    return state;
}

HostRouteState::~HostRouteState() {
    if (m_loopback_admissions) {
        ipc::SharedMemory::unmap_view(m_loopback_admissions, kLoopbackAdmissionSize);
    }
}

void HostRouteState::admit_capsule_loopback() {
#ifdef __APPLE__
    m_loopback_index = ::if_nametoindex("lo0");
    if (m_loopback_index == 0 || m_loopback_index > std::numeric_limits<u16>::max()) return;
    m_loopback_shared = ipc::SharedMemory::create_or_open(
        kLoopbackAdmissionName, kLoopbackAdmissionSize, true);
    if (!m_loopback_shared || m_loopback_shared->size() != kLoopbackAdmissionSize) return;
    m_loopback_admissions = static_cast<u64*>(
        m_loopback_shared->map_view(0, kLoopbackAdmissionSize));
    if (!m_loopback_admissions) return;

    for (usize i = 0; i < kLoopbackRoutes.size(); ++i) {
        const auto& expected = kLoopbackRoutes[i];
        bool no_route = false;
        const auto native = lookup_route(ipv4_address(htonl(expected.probe)), 0, no_route);
        if (!native || !matches_loopback(*native, m_loopback_index, expected)) continue;
        const u64 now = monotonic_millis();
        if (now == 0 || now > kAdmissionTimeMask) continue;
        const u64 admitted = (u64{m_loopback_index} << kAdmissionTimeBits) | now;
        std::atomic_ref<u64> slot(m_loopback_admissions[i]);
        u64 previous = slot.load(std::memory_order_acquire);
        while ((previous >> kAdmissionTimeBits) != m_loopback_index &&
               !slot.compare_exchange_weak(previous, admitted, std::memory_order_acq_rel)) {
        }
    }
#endif
}

void HostRouteState::admit_projected_ipv4(std::span<const Ipv4RouteAdmission> routes) {
    std::optional<HostRouteInventory> installed;
    for (const auto& candidate : routes) {
        const auto& row = candidate.row;
        if (!route_lease_current(candidate.lease_expires) ||
            (candidate.backing == Ipv4RouteBacking::DhcpRouter &&
             !has_admitted_dhcp_default(row, candidate.lease_expires))) continue;
        std::optional<HostRoute> native;
        if (candidate.backing == Ipv4RouteBacking::Selected) {
            bool no_route = false;
            native = lookup_route(ipv4_address(candidate.lookup_destination), 0, no_route);
            // Darwin keeps one unscoped route per destination and gives every
            // further connected interface the same route scoped to itself
            // (RTF_IFSCOPE). Windows lists each interface's rows, so a row
            // the unscoped lookup resolves through another interface is
            // looked up in its own interface's scope.
            if (row.index != 0 && (!native || native->index != row.index)) {
                native = lookup_route(ipv4_address(candidate.lookup_destination), row.index, no_route);
            }
        } else {
            if (!installed) installed = read_host_route_inventory(2);
            const auto find = std::ranges::find_if(installed->routes, [&](const HostRoute& route) {
                return matches_projected_ipv4(route, row, candidate.backing);
            });
            if (find != installed->routes.end()) native = *find;
            if (native && candidate.backing == Ipv4RouteBacking::LocalAddress) {
                bool no_route = false;
                const auto self = lookup_route(row.destination, 0, no_route);
                if (!self || !self->usable || !self->local || self->via_gateway ||
                    self->prefix_length != 32 || self->destination.ss_family != AF_INET ||
                    ipv4_network_order(self->destination) != ipv4_network_order(row.destination)) {
                    native.reset();
                }
            }
        }
        if (!native || !matches_projected_ipv4(*native, row, candidate.backing)) continue;

        // Keep projected route changes separate. In particular, a changed
        // interface, gateway, lease, or metric creates a new admission.
        std::string key = "routing-state:projected-ipv4-v1";
        for (u64 field : {row.luid, u64{row.index}, u64{ipv4_network_order(row.destination)},
                          u64{row.prefix_length}, u64{ipv4_network_order(row.next_hop)},
                          u64{row.valid_lifetime}, u64{row.preferred_lifetime}, u64{row.legacy_metric},
                          static_cast<u64>(candidate.lease_expires), u64{native->interface_scoped},
                          static_cast<u64>(candidate.backing)}) {
            key += ':' + std::to_string(field);
        }
        auto shared = ipc::SharedMemory::create_or_open(key, sizeof(u64), true);
        if (!shared || shared->size() != sizeof(u64)) continue;
        auto* mapping = static_cast<u64*>(shared->map_view(0, sizeof(u64)));
        if (!mapping) continue;
        const u64 now = monotonic_millis();
        u64 admitted = 0;
        if (now != 0) {
            std::atomic_ref<u64> stamp(*mapping);
            if (stamp.compare_exchange_strong(admitted, now, std::memory_order_acq_rel)) {
                admitted = now;
            }
        }
        ipc::SharedMemory::unmap_view(mapping, sizeof(u64));
        if (admitted != 0 && admitted <= now) {
            m_projected_routes.push_back(
                {row, std::move(shared), admitted, candidate.lease_expires,
                 native->interface_scoped, candidate.backing});
        }
    }
}

bool HostRouteState::has_admitted_dhcp_default(
    const RouteEntry& companion, i64 lease_expires) const {
    if (lease_expires <= 0 || companion.destination.ss_family != AF_INET) return false;
    const auto admitted = std::ranges::find_if(m_projected_routes, [&](const ProjectedRoute& route) {
        return route.backing == Ipv4RouteBacking::Selected && route.row.prefix_length == 0 &&
            route.lease_expires == lease_expires && route.row.index == companion.index &&
            route.row.luid == companion.luid &&
            ipv4_network_order(route.row.next_hop) == ipv4_network_order(companion.destination);
    });
    if (admitted == m_projected_routes.end()) return false;

    bool no_route = false;
    const auto native = lookup_route(ipv4_address(INADDR_ANY),
                                     admitted->interface_scoped ? admitted->row.index : 0, no_route);
    return native && native->interface_scoped == admitted->interface_scoped &&
        matches_projected_ipv4(*native, admitted->row, admitted->backing);
}

std::optional<RouteEntry> HostRouteState::admitted_projected_ipv4(const HostRoute& native) const {
    for (const auto& projected : m_projected_routes) {
        if (native.interface_scoped != projected.interface_scoped ||
            !route_lease_current(projected.lease_expires) ||
            !matches_projected_ipv4(native, projected.row, projected.backing) ||
            (projected.backing == Ipv4RouteBacking::DhcpRouter &&
             !has_admitted_dhcp_default(projected.row, projected.lease_expires))) {
            continue;
        }
        const u64 now = monotonic_millis();
        if (now < projected.admitted_millis) return std::nullopt;
        auto row = projected.row;
        row.age = static_cast<u32>(std::min<u64>(
            (now - projected.admitted_millis) / 1000, std::numeric_limits<u32>::max()));
        return row;
    }
    return std::nullopt;
}

RouteTableResult HostRouteState::query_routes(u16 family) {
    const auto dump = read_route_dump(family);
    if (dump.status != RouteStatus::Complete) return {dump.status, {}};
    return resolve_host_route_inventory({dump.bytes.get(), dump.length}, family,
        [this](const HostRoute& route) -> std::optional<RouteEntry> {
            if (route.destination.ss_family == AF_INET6) {
                return m_ipv6 ? m_ipv6(route) : std::nullopt;
            }
            for (usize i = 0; i < kLoopbackRoutes.size(); ++i) {
                if (auto row = admitted_ipv4_loopback(route, i)) return row;
            }
            return admitted_projected_ipv4(route);
        });
}

BestRouteResult HostRouteState::query_best_ipv4_route(u32 destination, u32 source) {
    ifaddrs* interfaces = nullptr;
    if (source != 0 && ::getifaddrs(&interfaces) != 0) {
        return {errno == ENOMEM ? RouteStatus::NoMemory : RouteStatus::Unavailable, {}};
    }
    const std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> owner(interfaces, &freeifaddrs);
    if (!source_matches_interface(interfaces, source, 0)) {
        return {RouteStatus::SourceNotFound, {}};
    }

    // The legacy route API has no multicast row. Validate the optional
    // source first, matching the order observed on Windows.
    if (IN_MULTICAST(ntohl(destination))) return {RouteStatus::NoRoutes, {}};

    bool no_route = false;
    const auto native = lookup_route(ipv4_address(destination), 0, no_route);
    if (!native) return {no_route ? RouteStatus::NoRoutes : RouteStatus::Unavailable, {}};
    const u32 host_order = ntohl(destination);
    if ((host_order & kLoopbackNetmask) == kLoopbackNetwork) {
        // Windows has a distinct broadcast host route that Darwin's subnet
        // route does not back.
        if (host_order == (kLoopbackNetwork | ~kLoopbackNetmask)) return {};
        const usize candidate = host_order == INADDR_LOOPBACK ? 0 : 1;
        const auto row = admitted_ipv4_loopback(*native, candidate);
        if (!row) return {};
        if (!source_matches_interface(interfaces, source, row->index)) {
            return {RouteStatus::SourceMismatch, {}};
        }
        return {RouteStatus::Complete, *row};
    }
    const auto row = admitted_projected_ipv4(*native);
    if (!row || !source_matches_interface(interfaces, source, row->index)) return {};
    return {RouteStatus::Complete, *row};
}

std::optional<RouteEntry> HostRouteState::admitted_ipv4_loopback(
    const HostRoute& native, usize candidate) const {
    const auto& expected = kLoopbackRoutes[candidate];
    if (!m_loopback_admissions || !matches_loopback(native, m_loopback_index, expected)) {
        return std::nullopt;
    }
    const u64 admitted = std::atomic_ref<u64>(m_loopback_admissions[candidate])
                             .load(std::memory_order_acquire);
    const u64 started = admitted & kAdmissionTimeMask;
    const u64 now = monotonic_millis();
    if ((admitted >> kAdmissionTimeBits) != m_loopback_index || started == 0 || now < started) {
        return {};
    }

    // Windows get_best_route_loopback_probe and ip_forward_table2_loopback_probe.
    // The age belongs to the capsule's verified admission.
    RouteEntry row;
    row.destination = native.destination;
    row.next_hop = ipv4_address(INADDR_ANY);
    row.luid = 0x0018000000000000ull; // Windows software loopback LUID
    row.index = native.index;
    row.prefix_length = native.prefix_length;
    row.valid_lifetime = std::numeric_limits<u32>::max();
    row.preferred_lifetime = std::numeric_limits<u32>::max();
    row.metric = 256; // local route offset
    row.loopback = expected.prefix_length == 32;
    row.autoconfigure_address = true;
    row.type = 3;       // MIB_IPROUTE_TYPE_DIRECT, ipmib.h
    row.protocol = 2;   // MIB_IPPROTO_LOCAL, nldef.h
    row.age = static_cast<u32>(std::min<u64>(
        (now - started) / 1000, std::numeric_limits<u32>::max()));
    row.legacy_metric = 331; // loopback interface 75 + on-link route offset 256
    row.alternate_metrics.fill(std::numeric_limits<u32>::max());
    return row;
}

/// RTM_GET for @p destination, scoped to @p scope_index when non-zero.
/// Returns nullopt with @p no_route set when the kernel has no route.
std::optional<HostRoute> lookup_route(const sockaddr_storage& destination,
                                      u32 scope_index, bool& no_route) {
    no_route = false;
#ifdef __APPLE__
    const int family = destination.ss_family;
    if (family != AF_INET && family != AF_INET6) return std::nullopt;
    const int fd = ::socket(PF_ROUTE, SOCK_RAW, family);
    if (fd < 0) return std::nullopt;
    const ScopedSocket socket_owner{fd};
    timeval timeout{1, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    // The routing message is packed: each sockaddr follows the previous one
    // (rounded to 4 bytes) directly after the 92-byte header. A struct with a
    // sockaddr_storage member would pad it to 96 and the kernel would read
    // the destination as zeros (the default route).
    alignas(rt_msghdr) std::array<u8, 512> buffer{};
    auto& header = *reinterpret_cast<rt_msghdr*>(buffer.data());
    header.rtm_version = RTM_VERSION;
    header.rtm_type = RTM_GET;
    // RTA_IFP asks for the outgoing interface and its address (RTA_IFA).
    header.rtm_addrs = RTA_DST | RTA_IFP;
    static std::atomic<u32> sequence{0};
    header.rtm_seq = static_cast<int>(sequence.fetch_add(1, std::memory_order_relaxed) + 1);
    header.rtm_pid = ::getpid();
    if (scope_index != 0) {
        header.rtm_flags = RTF_IFSCOPE;
        header.rtm_index = static_cast<u16>(scope_index);
    }
    const usize address_size = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    usize length = sizeof(rt_msghdr);
    std::memcpy(buffer.data() + length, &destination, address_size);
    buffer[length] = static_cast<u8>(address_size);
    length += address_size;
    sockaddr_dl link{};
    link.sdl_len = sizeof(sockaddr_dl);
    link.sdl_family = AF_LINK;
    std::memcpy(buffer.data() + length, &link, sizeof(link));
    length += sizeof(sockaddr_dl);
    header.rtm_msglen = static_cast<u16>(length);
    const auto request_pid = header.rtm_pid;
    const auto request_seq = header.rtm_seq;
    if (::write(fd, buffer.data(), length) != static_cast<ssize_t>(length)) {
        no_route = errno == ESRCH || errno == ENETUNREACH || errno == EHOSTUNREACH;
        return std::nullopt;
    }
    for (;;) {
        alignas(rt_msghdr) std::array<u8, 4096> response{};
        const auto count = ::read(fd, response.data(), response.size());
        if (count < static_cast<ssize_t>(sizeof(rt_msghdr))) return std::nullopt;
        rt_msghdr reply;
        std::memcpy(&reply, response.data(), sizeof(reply));
        if (reply.rtm_version != RTM_VERSION || reply.rtm_type != RTM_GET ||
            reply.rtm_pid != request_pid || reply.rtm_seq != request_seq) {
            continue;
        }
        if (reply.rtm_msglen < sizeof(reply) || reply.rtm_msglen > count) return std::nullopt;
        if (reply.rtm_errno != 0) {
            no_route = reply.rtm_errno == ESRCH || reply.rtm_errno == ENETUNREACH ||
                       reply.rtm_errno == EHOSTUNREACH;
            return std::nullopt;
        }
        const auto message = decode_host_route_message(
            std::span<const u8>(response.data(), static_cast<usize>(count)));
        if (!message || message->route.destination.ss_family != family) return std::nullopt;
        return message->route;
    }
#else
    (void)destination; (void)scope_index;
    return std::nullopt;
#endif
}

int select_datagram_source(sockaddr_storage destination, socklen_t length,
                           sockaddr_storage& source) {
    // A UDP connect selects a source without sending a packet. Darwin
    // rejects remote port zero, which is valid for a Winsock routing query.
    if (destination.ss_family == AF_INET) {
        auto* ipv4 = reinterpret_cast<sockaddr_in*>(&destination);
        if (ipv4->sin_port == 0) ipv4->sin_port = htons(9);
    } else if (destination.ss_family == AF_INET6) {
        auto* ipv6 = reinterpret_cast<sockaddr_in6*>(&destination);
        if (ipv6->sin6_port == 0) ipv6->sin6_port = htons(9);
    }
    const int fd = ::socket(destination.ss_family, SOCK_DGRAM, 0);
    if (fd < 0) return errno;
    const ScopedSocket socket_owner{fd};
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&destination), length) != 0) {
        return errno;
    }
    socklen_t source_length = sizeof(source);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&source), &source_length) != 0) {
        return ENETUNREACH;
    }
    if (source.ss_family == AF_INET) {
        reinterpret_cast<sockaddr_in*>(&source)->sin_port = 0;
    } else if (source.ss_family == AF_INET6) {
        reinterpret_cast<sockaddr_in6*>(&source)->sin6_port = 0;
    }
    return 0;
}

} // namespace vitreo::winapi::networking
