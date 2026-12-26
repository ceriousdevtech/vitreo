// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/common.hpp>

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <sys/socket.h>
#include <vector>

namespace vitreo::winapi::networking {

// A route that the networking backend can describe completely to Windows.
// Addresses are native sockaddr images, never guest pointers.
struct RouteEntry {
    sockaddr_storage destination{};
    sockaddr_storage next_hop{};
    u64 luid = 0;
    u32 index = 0;
    u8 prefix_length = 0;
    u8 site_prefix_length = 0;
    u32 valid_lifetime = 0;
    u32 preferred_lifetime = 0;
    u32 metric = 0;
    u32 protocol = 0;
    u32 age = 0;
    u32 origin = 0;
    bool loopback = false;
    bool autoconfigure_address = false;
    bool publish = false;
    bool immortal = false;
    u32 policy = 0;
    u32 type = 0;
    u32 next_hop_as = 0;
    u32 legacy_metric = 0;
    std::array<u32, 4> alternate_metrics{};
};

enum class RouteStatus { Complete, NoRoutes, SourceNotFound, SourceMismatch, Unavailable, NoMemory };

struct RouteTableResult {
    RouteStatus status = RouteStatus::Unavailable;
    std::vector<RouteEntry> rows;
};

struct BestRouteResult {
    RouteStatus status = RouteStatus::Unavailable;
    RouteEntry row;
};

class RouteState {
public:
    virtual ~RouteState() = default;
    virtual RouteTableResult query_routes(u16 family) = 0;
    virtual BestRouteResult query_best_ipv4_route(u32 destination, u32 source) = 0;
};

RouteState& host_route_state();

// Complete rows from the capsule's projected interface configuration. The
// native backend must independently verify the actual route and interface.
enum class Ipv4RouteBacking { Selected, LocalAddress, Multicast, LimitedBroadcast, DhcpRouter };

struct Ipv4RouteAdmission {
    RouteEntry row;
    u32 lookup_destination; // network byte order
    i64 lease_expires = 0; // Unix seconds, zero for routes without a DHCP lease
    Ipv4RouteBacking backing = Ipv4RouteBacking::Selected;
};

struct HostRoute;
using Ipv6RouteDescription = std::function<std::optional<RouteEntry>(const HostRoute&)>;

/// Admit verified routes before guest execution and hold their shared lifetime.
[[nodiscard]] std::unique_ptr<RouteState> open_capsule_route_state(
    std::span<const Ipv4RouteAdmission> routes = {}, Ipv6RouteDescription ipv6 = {});

} // namespace vitreo::winapi::networking
