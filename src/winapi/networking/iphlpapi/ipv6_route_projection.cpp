// SPDX-License-Identifier: LGPL-2.1-only
#include "ipv6_route_projection.hpp"

#include "host_interfaces.hpp"
#include "ipc/shared_memory.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <limits>
#include <netinet/in.h>
#include <new>
#include <time.h>

#ifdef __APPLE__
#include <netinet/icmp6.h>
#include <netinet6/in6_var.h>
// The C SDK declares prf_ra inside in6_prflags and refers to it at file
// scope in nd6.h. In C++ the declaration is nested instead.
using DarwinPrefixRaFlags = decltype(in6_prflags{}.prf_ra);
struct prf_ra : DarwinPrefixRaFlags {};
static_assert(sizeof(prf_ra) == sizeof(DarwinPrefixRaFlags));
static_assert(alignof(prf_ra) == alignof(DarwinPrefixRaFlags));
#include <netinet6/nd6.h>
#include <sys/sysctl.h>
#endif

namespace vitreo::winapi::networking {
namespace {

constexpr u32 kInfiniteLifetime = std::numeric_limits<u32>::max();
// Native x86/x64 iphlp_ipv6_route_probe, SDK nldef.h.
constexpr u32 kLocalRouteProtocol = 2;
constexpr u32 kLocalRouteMetric = 256;
constexpr u32 kWellKnownOrigin = 1;
constexpr u32 kManagedRouteProtocol = 3; // SDK MIB_IPPROTO_NETMGMT
constexpr u32 kUnspecifiedRouteProtocol = 1; // SDK MIB_IPPROTO_OTHER, not an ICMP redirect
constexpr u32 kRouterAdvertisementOrigin = 3; // SDK NlroRouterAdvertisement
constexpr u32 kUnusedMetric = std::numeric_limits<u32>::max();

u64 route_millis() {
#ifdef __APPLE__
    return ::clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1000000;
#else
    timespec ts{};
    if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<u64>(ts.tv_sec) * 1000 + static_cast<u64>(ts.tv_nsec) / 1000000;
#endif
}

sockaddr_storage ipv6_image(in6_addr bytes) {
    sockaddr_storage result{};
    auto& ipv6 = reinterpret_cast<sockaddr_in6&>(result);
    ipv6.sin6_family = AF_INET6;
    ipv6.sin6_addr = bytes;
    return result;
}

std::optional<in6_addr> unscoped_address(const sockaddr_in6& native, u32 index) {
    if (native.sin6_scope_id && native.sin6_scope_id != index) return std::nullopt;
    auto bytes = native.sin6_addr;
    // XNU encodes the interface zone in bytes 2–3 for link-local and
    // interface/link-scoped multicast. Windows rows carry the interface
    // separately through InterfaceIndex/InterfaceLuid.
    const u8 scope = bytes.s6_addr[1] & 0x0F;
    if (IN6_IS_ADDR_LINKLOCAL(&bytes) ||
        (IN6_IS_ADDR_MULTICAST(&bytes) && (scope == 1 || scope == 2))) {
        const u32 zone = (u32{bytes.s6_addr[2]} << 8) | bytes.s6_addr[3];
        if (zone && zone != index) return std::nullopt;
        bytes.s6_addr[2] = 0;
        bytes.s6_addr[3] = 0;
    }
    return bytes;
}

std::optional<in6_addr> unscoped_address(const HostRoute& route) {
    return unscoped_address(reinterpret_cast<const sockaddr_in6&>(route.destination), route.index);
}

#ifdef __APPLE__
struct NdDump {
    std::unique_ptr<u8[]> bytes;
    usize size = 0;
};

NdDump read_nd6(int selector) {
    int mib[] = {CTL_NET, PF_INET6, IPPROTO_ICMPV6, selector};
    for (int attempt = 0; attempt < 3; ++attempt) {
        usize capacity = 0;
        if (::sysctl(mib, std::size(mib), nullptr, &capacity, nullptr, 0) != 0 || !capacity) break;
        auto bytes = std::unique_ptr<u8[]>(new (std::nothrow) u8[capacity]);
        if (!bytes) break;
        usize size = capacity;
        if (::sysctl(mib, std::size(mib), bytes.get(), &size, nullptr, 0) != 0) {
            if (errno == ENOMEM) continue;
            break;
        }
        if (size <= capacity) return {std::move(bytes), size};
        break;
    }
    return {};
}

bool matching_router(const in6_defrouter& router, const HostRoute& native, const in6_addr& gateway) {
    constexpr unsigned ineligible = NDDRF_MAPPED | NDDRF_INELIGIBLE | NDDRF_LOCAL;
    if (router.if_index != native.index || router.rtaddr.sin6_family != AF_INET6 ||
        !(router.stateflags & NDDRF_INSTALLED) || (router.stateflags & ineligible) != 0 ||
        bool(router.stateflags & NDDRF_IFSCOPE) != native.interface_scoped) return false;
    const auto installed = unscoped_address(router.rtaddr, native.index);
    return installed && std::memcmp(&*installed, &gateway, sizeof(gateway)) == 0;
}

template <typename Record, typename Member>
bool nd_record(std::span<const u8>& bytes, Record& record, u16 Record::*count) {
    if (bytes.size() < sizeof(record)) return false;
    std::memcpy(&record, bytes.data(), sizeof(record));
    bytes = bytes.subspan(sizeof(record));
    return record.*count <= bytes.size() / sizeof(Member);
}

u32 remaining(u64 duration, u64 expires, u64 now) {
    if (duration == kInfiniteLifetime) return expires == 0 ? kInfiniteLifetime : 0;
    if (duration >= kInfiniteLifetime || expires <= now) return 0;
    return static_cast<u32>(std::min(duration, expires - now));
}
#endif

std::optional<sockaddr_storage> static_scoped_gateway(const HostRoute& native) {
#ifdef __APPLE__
    if (native.destination.ss_family != AF_INET6 || native.gateway.ss_family != AF_INET6 ||
        native.prefix_length != 0 || !native.via_gateway || !native.usable ||
        !native.interface_scoped || native.defunct || native.expires_at != 0) return std::nullopt;
    const auto destination = unscoped_address(native);
    const auto gateway = unscoped_address(reinterpret_cast<const sockaddr_in6&>(native.gateway),
                                          native.index);
    if (!destination || !IN6_IS_ADDR_UNSPECIFIED(&*destination) ||
        !gateway || !IN6_IS_ADDR_LINKLOCAL(&*gateway)) return std::nullopt;

    const auto dump = read_nd6(ICMPV6CTL_ND6_DRLIST);
    if (dump.size % sizeof(in6_defrouter) != 0) return std::nullopt;
    for (usize offset = 0; offset < dump.size; offset += sizeof(in6_defrouter)) {
        in6_defrouter router{};
        std::memcpy(&router, dump.bytes.get() + offset, sizeof(router));
        if (router.expire == 0 && (router.stateflags & NDDRF_STATIC) &&
            matching_router(router, native, *gateway)) {
            auto result = ipv6_image(*gateway);
            reinterpret_cast<sockaddr_in6&>(result).sin6_scope_id = native.index;
            return result;
        }
    }
#else
    (void)native;
#endif
    return std::nullopt;
}

std::optional<RouteEntry> managed_default(const HostRoute& native, const iphlp::Snapshot& interfaces) {
    if (!native.via_gateway) return std::nullopt;
    const auto* iface = interfaces.by_index(native.index);
    if (!iface || !iface->ipv6_enabled || !iface->luid) return std::nullopt;
    const auto gateway = static_scoped_gateway(native);
    if (!gateway) return std::nullopt;

    // Admit this as a manually configured, interface-scoped route in the
    // capsule. ND6 confirms the exact installed static router has no timer.
    // The capsule does not publish a foreign route or use it to configure
    // interface addresses. Its offset is zero within the verified scope.
    RouteEntry row;
    row.destination = ipv6_image({});
    row.next_hop = *gateway;
    row.luid = iface->luid;
    row.index = iface->index;
    row.valid_lifetime = row.preferred_lifetime = kInfiniteLifetime;
    row.immortal = true;
    row.protocol = kManagedRouteProtocol;
    return row;
}

#ifdef __APPLE__
struct RouterAdvertisement {
    sockaddr_storage next_hop;
    u32 valid;
    u32 preferred;
    bool autoconfigure;
};

std::optional<RouterAdvertisement> on_link_prefix(const HostRoute& native,
                                                  const in6_addr& destination,
                                                  bool kernel_link_local) {
    const auto time = ::time(nullptr);
    if (time < 0) return std::nullopt;
    const auto dump = read_nd6(ICMPV6CTL_ND6_PRLIST);
    std::span<const u8> bytes(dump.bytes.get(), dump.size);
    while (!bytes.empty()) {
        in6_prefix prefix{};
        if (!nd_record<in6_prefix, sockaddr_in6>(bytes, prefix, &in6_prefix::advrtrs)) break;
        bytes = bytes.subspan(prefix.advrtrs * sizeof(sockaddr_in6));
        if (prefix.if_index != native.index || prefix.prefixlen != native.prefix_length ||
            prefix.prefix.sin6_family != AF_INET6 || !prefix.raflags.onlink ||
            !(prefix.flags & NDPRF_ONLINK) || (prefix.flags & NDPRF_DETACHED) ||
            bool(prefix.flags & NDPRF_IFSCOPE) != native.interface_scoped) continue;
        const auto address = unscoped_address(prefix.prefix, native.index);
        if (!address || std::memcmp(&*address, &destination, sizeof(destination)) != 0) continue;
        if (kernel_link_local) {
            if ((prefix.flags & NDPRF_STATIC) && prefix.expire == 0 &&
                prefix.vltime == kInfiniteLifetime && prefix.pltime == kInfiniteLifetime) {
                return RouterAdvertisement{ipv6_image({}), kInfiniteLifetime, kInfiniteLifetime, true};
            }
            continue;
        }
        if ((prefix.flags & NDPRF_STATIC) || prefix.origin != PR_ORIG_RA ||
            !prefix.advrtrs || prefix.vltime < prefix.pltime) continue;
        const u32 valid = remaining(prefix.vltime, prefix.expire, static_cast<u64>(time));
        if (!valid) continue;
        const auto difference = prefix.vltime - prefix.pltime;
        if (valid == kInfiniteLifetime && difference != 0) continue;
        const u32 preferred = difference >= valid ? 0 : valid - static_cast<u32>(difference);
        return RouterAdvertisement{ipv6_image({}), valid, preferred, bool(prefix.raflags.autonomous)};
    }
    return std::nullopt;
}

std::optional<RouterAdvertisement> route_information(const HostRoute& native,
                                                     const in6_addr& destination) {
    if (native.gateway.ss_family != AF_INET6 || native.prefix_length == 0) return std::nullopt;
    const auto gateway = unscoped_address(reinterpret_cast<const sockaddr_in6&>(native.gateway),
                                          native.index);
    const auto time = ::time(nullptr);
    if (time < 0 || !gateway || !IN6_IS_ADDR_LINKLOCAL(&*gateway)) return std::nullopt;
    const auto dump = read_nd6(ICMPV6CTL_ND6_RTILIST);
    std::span<const u8> bytes(dump.bytes.get(), dump.size);
    while (!bytes.empty()) {
        in6_route_info info{};
        if (!nd_record<in6_route_info, in6_defrouter>(bytes, info, &in6_route_info::defrtrs)) break;
        const auto routers = bytes.first(info.defrtrs * sizeof(in6_defrouter));
        bytes = bytes.subspan(routers.size());
        if (info.prefixlen != native.prefix_length ||
            std::memcmp(&info.prefix, &destination, sizeof(destination)) != 0) continue;
        for (usize offset = 0; offset < routers.size(); offset += sizeof(in6_defrouter)) {
            in6_defrouter router{};
            std::memcpy(&router, routers.data() + offset, sizeof(router));
            if ((router.stateflags & NDDRF_STATIC) || !matching_router(router, native, *gateway)) continue;
            // RTILIST shares DRLIST's ABI. The absolute expiry determines
            // validity even if the exported 16-bit router lifetime truncates.
            if (router.expire <= static_cast<u64>(time)) continue;
            const auto lifetime = static_cast<u32>(std::min<u64>(
                router.expire - static_cast<u64>(time), kInfiniteLifetime - 1));
            auto hop = ipv6_image(*gateway);
            reinterpret_cast<sockaddr_in6&>(hop).sin6_scope_id = native.index;
            return RouterAdvertisement{hop, lifetime, lifetime, false};
        }
    }
    return std::nullopt;
}
#endif

std::optional<RouteEntry> advertised_route(const HostRoute& native,
                                           const iphlp::Snapshot& interfaces) {
#ifdef __APPLE__
    if (native.destination.ss_family != AF_INET6 || !native.usable || native.defunct ||
        native.local || native.multicast || native.neighbor_cache ||
        native.derived_direct_cache || native.derived_gateway_cache || native.expires_at != 0) {
        return std::nullopt;
    }
    const auto* iface = interfaces.by_index(native.index);
    const auto address = unscoped_address(native);
    if (!iface || !iface->ipv6_enabled || !iface->luid || !address ||
        IN6_IS_ADDR_MULTICAST(&*address) || IN6_IS_ADDR_LINKLOCAL(&*address)) return std::nullopt;
    const auto backing = native.via_gateway ? route_information(native, *address)
                                            : on_link_prefix(native, *address, false);
    if (!backing) return std::nullopt;
    RouteEntry row;
    row.destination = ipv6_image(*address);
    row.next_hop = backing->next_hop;
    row.luid = iface->luid;
    row.index = iface->index;
    row.prefix_length = native.prefix_length;
    row.valid_lifetime = backing->valid;
    row.preferred_lifetime = backing->preferred;
    row.metric = kUnusedMetric; // Native RA preference stays in Darwin's route selection.
    row.protocol = kUnspecifiedRouteProtocol;
    row.origin = kRouterAdvertisementOrigin;
    row.autoconfigure_address = backing->autoconfigure;
    return row;
#else
    (void)native;
    (void)interfaces;
    return std::nullopt;
#endif
}

std::optional<RouteEntry> intrinsic_route(const HostRoute& native, const iphlp::Snapshot& interfaces) {
    if (native.destination.ss_family != AF_INET6 || !native.usable || native.via_gateway ||
        native.neighbor_cache || native.derived_gateway_cache || native.derived_direct_cache || native.defunct ||
        native.expires_at != 0) return std::nullopt;
    const auto* iface = interfaces.by_index(native.index);
    if (!iface || !iface->luid || !iface->ipv6_enabled) return std::nullopt;
    const auto normalized = unscoped_address(native);
    if (!normalized) return std::nullopt;
    const auto& address = *normalized;
    const bool loopback = IN6_IS_ADDR_LOOPBACK(&address) && native.prefix_length == 128 &&
                          native.local && iface->loopback;
    const u8 route_scope = address.s6_addr[1];
    const bool intrinsic_multicast_prefix =
        (native.prefix_length == 8 && route_scope == 0) ||
        (native.prefix_length == 32 && (route_scope == 1 || route_scope == 2));
    const bool multicast = native.multicast && IN6_IS_ADDR_MULTICAST(&address) &&
                           !native.local && native.interface_scoped && intrinsic_multicast_prefix &&
                           std::all_of(address.s6_addr + 2, address.s6_addr + 16,
                                       [](u8 byte) { return byte == 0; });
    const bool link_local = IN6_IS_ADDR_LINKLOCAL(&address) &&
        ((native.local && native.prefix_length == 128) ||
         (!native.local && native.prefix_length == 64)) &&
        std::ranges::any_of(iface->unicast, [&](const iphlp::UnicastAddress& unicast) {
            const auto& candidate = unicast.address;
            if (candidate.family != iphlp::kGuestAfInet6 ||
                unicast.valid_lifetime != kInfiniteLifetime ||
                unicast.preferred_lifetime != kInfiniteLifetime) return false;
            const usize bytes = native.prefix_length / 8;
            return std::memcmp(candidate.bytes.data(), &address, bytes) == 0;
        });
    bool loopback_link = false;
#ifdef __APPLE__
    if (!link_local && !native.local && native.prefix_length == 64 && iface->loopback &&
        IN6_IS_ADDR_LINKLOCAL(&address)) {
        loopback_link = on_link_prefix(native, address, true).has_value();
    }
#endif
    if (!loopback && !multicast && !link_local && !loopback_link) return std::nullopt;

    RouteEntry row;
    row.destination = ipv6_image(address);
    row.next_hop = ipv6_image({});
    row.luid = iface->luid;
    row.index = iface->index;
    row.prefix_length = native.prefix_length;
    row.valid_lifetime = row.preferred_lifetime = kInfiniteLifetime;
    row.metric = kLocalRouteMetric;
    row.protocol = kLocalRouteProtocol;
    row.origin = multicast ? kWellKnownOrigin : 0;
    row.loopback = native.local;
    row.autoconfigure_address = true;
    return row;
}

} // namespace

Ipv6RouteProjection::Ipv6RouteProjection(std::span<const HostRoute> routes,
                                         const iphlp::Snapshot& interfaces) {
    if (!interfaces.ok) return;
    for (const auto& native : routes) {
        auto row = native.via_gateway ? managed_default(native, interfaces)
                                      : intrinsic_route(native, interfaces);
        if (!row) row = advertised_route(native, interfaces);
        if (!row) continue;
        const auto& address = reinterpret_cast<const sockaddr_in6&>(row->destination).sin6_addr;
        std::string key = "routing-state:intrinsic-ipv6-v1:" + std::to_string(row->luid) +
                          ':' + std::to_string(row->index) + ':' +
                          std::to_string(row->prefix_length) + ':' +
                          std::to_string(native.interface_scoped) + ':' +
                          std::to_string(row->origin) + ':' + std::to_string(row->protocol);
        constexpr char hex[] = "0123456789abcdef";
        const auto& hop = reinterpret_cast<const sockaddr_in6&>(row->next_hop).sin6_addr;
        for (const auto* image : {&address, &hop}) {
            for (u8 byte : image->s6_addr) {
                key.push_back(hex[byte >> 4]);
                key.push_back(hex[byte & 0x0F]);
            }
        }
        auto shared = ipc::SharedMemory::create_or_open(key, sizeof(u64), true);
        if (!shared || shared->size() != sizeof(u64)) continue;
        auto* stamp = static_cast<u64*>(shared->map_view(0, sizeof(u64)));
        if (!stamp) continue;
        const u64 now = route_millis();
        u64 installed = 0;
        if (now && std::atomic_ref<u64>(*stamp).compare_exchange_strong(
                       installed, now, std::memory_order_acq_rel)) {
            installed = now;
        }
        ipc::SharedMemory::unmap_view(stamp, sizeof(u64));
        if (installed && installed <= now) {
            m_routes.push_back({*row, std::move(shared), installed, native.interface_scoped, native.via_gateway});
        }
    }
}

std::optional<RouteEntry> Ipv6RouteProjection::describe(const HostRoute& native) const {
    if (native.destination.ss_family != AF_INET6 || !native.usable ||
        native.defunct || native.neighbor_cache || native.derived_gateway_cache ||
        native.derived_direct_cache || native.expires_at != 0) return std::nullopt;
    const auto normalized = unscoped_address(native);
    if (!normalized) return std::nullopt;
    const u64 now = route_millis();
    for (const auto& admission : m_routes) {
        const auto& row = admission.row;
        if (row.index != native.index || row.prefix_length != native.prefix_length ||
            row.loopback != native.local || admission.scoped != native.interface_scoped ||
            (row.origin == kWellKnownOrigin) != native.multicast ||
            admission.via_gateway != native.via_gateway) continue;
        const auto& admitted_address = reinterpret_cast<const sockaddr_in6&>(row.destination).sin6_addr;
        if (std::memcmp(&admitted_address, &*normalized, sizeof(admitted_address)) != 0 ||
            now < admission.installed_ms) continue;
        auto result = row;
        if (row.protocol == kManagedRouteProtocol) {
            const auto gateway = static_scoped_gateway(native);
            if (!gateway || std::memcmp(&*gateway, &row.next_hop, sizeof(*gateway)) != 0) continue;
        }
#ifdef __APPLE__
        if (row.protocol == kUnspecifiedRouteProtocol) {
            const auto backing = native.via_gateway ? route_information(native, admitted_address)
                                                    : on_link_prefix(native, admitted_address, false);
            if (!backing || std::memcmp(&row.next_hop, &backing->next_hop, sizeof(row.next_hop)) != 0)
                continue;
            result.valid_lifetime = backing->valid;
            result.preferred_lifetime = backing->preferred;
            result.autoconfigure_address = backing->autoconfigure;
        }
#endif
        result.age = static_cast<u32>(std::min<u64>((now - admission.installed_ms) / 1000,
                                                   std::numeric_limits<u32>::max()));
        return result;
    }
    return std::nullopt;
}

} // namespace vitreo::winapi::networking
