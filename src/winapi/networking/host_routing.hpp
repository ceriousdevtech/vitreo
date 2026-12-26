// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "route_state.hpp"

#include <vitreo/common.hpp>

#include <functional>
#include <optional>
#include <span>
#include <sys/socket.h>

namespace vitreo::winapi::networking {

struct HostRoute {
    u32 index = 0;
    u8 prefix_length = 0;
    bool local = false;
    bool multicast = false;
    bool usable = false;
    bool via_gateway = false;
    bool neighbor_cache = false;
    bool derived_gateway_cache = false;
    bool derived_direct_cache = false;
    bool defunct = false;
    bool interface_scoped = false;
    i64 expires_at = 0; // Native expiration as Unix seconds, zero if unset.
    sockaddr_storage destination{};
    sockaddr_storage gateway{};
    sockaddr_storage source{};
};

struct HostRouteMessage {
    HostRoute route;
    usize length = 0;
};

/// Parse one Darwin RTM_GET or RTM_GET2 record from a datagram or route dump.
/// A non-IP destination has no native address in the result.
[[nodiscard]] std::optional<HostRouteMessage> decode_host_route_message(
    std::span<const u8> bytes);

/// A table is complete only if every eligible entry of the requested
/// Windows address family has a complete route description.
[[nodiscard]] RouteTableResult resolve_host_route_inventory(
    std::span<const u8> bytes, u16 family,
    const std::function<std::optional<RouteEntry>(const HostRoute&)>& describe);

struct HostRouteInventory {
    RouteStatus status = RouteStatus::Unavailable;
    std::vector<HostRoute> routes;
};

/// Read a complete native snapshot for the requested Windows address family.
[[nodiscard]] HostRouteInventory read_host_route_inventory(u16 family);

/// Query the native routing table without transmitting a packet.
/// Unsupported route metadata is outside this result's scope.
[[nodiscard]] std::optional<HostRoute> lookup_route(
    const sockaddr_storage& destination, u32 scope_index, bool& no_route);

/// Determine the kernel's datagram source address using a disposable socket.
/// Returns a host errno on failure and clears the source port on success.
[[nodiscard]] int select_datagram_source(
    sockaddr_storage destination, socklen_t length, sockaddr_storage& source);

} // namespace vitreo::winapi::networking
