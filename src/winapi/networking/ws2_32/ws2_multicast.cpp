// SPDX-License-Identifier: LGPL-2.1-only

/// @file ws2_multicast.cpp
/// @brief The interface multicast leaves by, and group membership

#include "winapi/networking/ws2_32/ws2_32.hpp"
#include "winapi/networking/ws2_32/ws2_32_internal.hpp"

#include <cerrno>
#include <cstring>
#include <memory>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace vitreo::winapi::inline ws2_32 {

namespace {

struct FreeInterfaces {
    void operator()(ifaddrs* list) const { ::freeifaddrs(list); }
};
using Interfaces = std::unique_ptr<ifaddrs, FreeInterfaces>;

Interfaces interfaces() {
    ifaddrs* list = nullptr;
    return Interfaces(::getifaddrs(&list) == 0 ? list : nullptr);
}

bool same_address(const sockaddr* a, const sockaddr* b) {
    if (a == nullptr || a->sa_family != b->sa_family) return false;
    if (a->sa_family == AF_INET) {
        return reinterpret_cast<const sockaddr_in*>(a)->sin_addr.s_addr ==
               reinterpret_cast<const sockaddr_in*>(b)->sin_addr.s_addr;
    }
    return a->sa_family == AF_INET6 &&
           IN6_ARE_ADDR_EQUAL(&reinterpret_cast<const sockaddr_in6*>(a)->sin6_addr,
                              &reinterpret_cast<const sockaddr_in6*>(b)->sin6_addr);
}

/// The index of the interface that holds @p address, 0 if none does.
u32 interface_of(const sockaddr* address) {
    const Interfaces list = interfaces();
    for (const ifaddrs* at = list.get(); at != nullptr; at = at->ifa_next) {
        if (same_address(at->ifa_addr, address)) return ::if_nametoindex(at->ifa_name);
    }
    return 0;
}

/// The interface of the default route, or 0.
u32 default_route_interface() {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;
    // Connecting a datagram socket sends nothing. 192.0.2.1 is nobody's
    // address (RFC 5737), so only the default route leads to it.
    sockaddr_in address{};
    address.sin_len = sizeof(address);
    address.sin_family = AF_INET;
    address.sin_port = htons(9);
    address.sin_addr.s_addr = htonl(0xC0000201);
    socklen_t length = sizeof(address);
    const bool found = ::connect(fd, reinterpret_cast<sockaddr*>(&address), length) == 0 &&
                       ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) == 0;
    ::close(fd);
    return found ? interface_of(reinterpret_cast<sockaddr*>(&address)) : 0;
}

/// The interface IPv6 multicast uses when the program names none. Windows has
/// a multicast route on every interface; the host has none, and refuses.
u32 default_interface_v6() {
    const u32 preferred = default_route_interface();
    const Interfaces list = interfaces();
    u32 other = 0;
    u32 loopback = 0;
    for (const ifaddrs* at = list.get(); at != nullptr; at = at->ifa_next) {
        constexpr unsigned kUsable = IFF_UP | IFF_RUNNING | IFF_MULTICAST;
        if (at->ifa_addr == nullptr || at->ifa_addr->sa_family != AF_INET6 ||
            (at->ifa_flags & kUsable) != kUsable) {
            continue;
        }
        const u32 index = ::if_nametoindex(at->ifa_name);
        if (index == preferred) return index;
        if ((at->ifa_flags & IFF_LOOPBACK) != 0) {
            if (loopback == 0) loopback = index;
        } else if (other == 0 && (at->ifa_flags & IFF_POINTOPOINT) == 0) {
            other = index;
        }
    }
    return other != 0 ? other : loopback;
}

bool set_interface_v6(int fd, u32 index) {
    return index != 0 && ::setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, &index,
                                      sizeof(index)) == 0;
}

u32 change_membership_v4(int fd, bool join, const ip_mreq& request) {
    const u32 on = ntohl(request.imr_interface.s_addr);
    if (!join && on > 0x00FFFFFF) {
        // The host leaves a group joined elsewhere when no interface has the
        // address (drop_nobody).
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr = request.imr_interface;
        if (interface_of(reinterpret_cast<const sockaddr*>(&address)) == 0) {
            return WSAEADDRNOTAVAIL;
        }
    }
    return ::setsockopt(fd, IPPROTO_IP, join ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP,
                        &request, sizeof(request)) == 0
               ? 0u : Ws2Manager::errno_to_wsa(errno);
}

u32 change_membership_v6(int fd, bool join, ipv6_mreq request) {
    const auto change = [&] {
        return ::setsockopt(fd, IPPROTO_IPV6, join ? IPV6_JOIN_GROUP : IPV6_LEAVE_GROUP,
                            &request, sizeof(request)) == 0;
    };
    const bool any = request.ipv6mr_interface == 0;
    if (any) request.ipv6mr_interface = default_interface_v6();
    if (change()) return 0;
    int error = errno;
    if (any && !join) {
        // The group may have been joined on a named interface (drop_default).
        if (struct if_nameindex* const names = ::if_nameindex(); names != nullptr) {
            for (const auto* at = names; at->if_index != 0 && error != 0; ++at) {
                request.ipv6mr_interface = at->if_index;
                if (change()) error = 0;
            }
            ::if_freenameindex(names);
        }
    }
    return error == 0 ? 0u : Ws2Manager::errno_to_wsa(error);
}

} // namespace

void ws2_multicast_from_bound_address(int fd) {
    int type = 0;
    socklen_t length = sizeof(type);
    if (::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) != 0 || type != SOCK_DGRAM) return;
    sockaddr_storage local{};
    length = sizeof(local);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&local), &length) != 0) return;
    if (local.ss_family == AF_INET) {
        const in_addr address = reinterpret_cast<const sockaddr_in*>(&local)->sin_addr;
        if (address.s_addr == 0 || address.s_addr == INADDR_BROADCAST) return;
        (void)::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &address, sizeof(address));
    } else if (local.ss_family == AF_INET6) {
        const auto& address = *reinterpret_cast<const sockaddr_in6*>(&local);
        if (IN6_IS_ADDR_UNSPECIFIED(&address.sin6_addr) ||
            IN6_IS_ADDR_V4MAPPED(&address.sin6_addr)) {
            return;
        }
        (void)set_interface_v6(fd, address.sin6_scope_id != 0
                                       ? address.sin6_scope_id
                                       : interface_of(reinterpret_cast<const sockaddr*>(&local)));
    }
}

u32 ws2_set_multicast_interface(int fd, bool six, u32 value) {
    if (!six) {
        if (::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &value, sizeof(value)) != 0) {
            return Ws2Manager::errno_to_wsa(errno);
        }
    } else if (value == 0) {
        // The host cannot return to "no interface"; ws2_find_multicast_interface
        // would choose this one.
        (void)set_interface_v6(fd, default_interface_v6());
    } else if (!set_interface_v6(fd, value)) {
        return WSAEINVAL;                               // if_nobody
    }
    // A bound address goes before the option (lan_if_loopback, loopback_if_lan).
    ws2_multicast_from_bound_address(fd);
    return 0;
}

bool ws2_find_multicast_interface(int fd, const struct sockaddr* to) {
    if (to == nullptr || to->sa_family != AF_INET6) return false;
    const auto& address = *reinterpret_cast<const sockaddr_in6*>(to);
    if (!IN6_IS_ADDR_MULTICAST(&address.sin6_addr) || address.sin6_scope_id != 0) return false;
    u32 current = 0;
    socklen_t length = sizeof(current);
    if (::getsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, &current, &length) != 0 ||
        current != 0) {
        return false;
    }
    return set_interface_v6(fd, default_interface_v6());
}

u32 ws2_change_membership(int fd, bool six, bool join, const void* request) {
    // join_not_a_group, join_2: the host's EINVAL and EADDRINUSE.
    if (six) {
        ipv6_mreq group{};
        std::memcpy(&group, request, sizeof(group));
        if (!IN6_IS_ADDR_MULTICAST(&group.ipv6mr_multiaddr)) return WSAEADDRNOTAVAIL;
        const u32 error = change_membership_v6(fd, join, group);
        return error == WSAEADDRINUSE ? WSAEINVAL : error;
    }
    ip_mreq group{};
    std::memcpy(&group, request, sizeof(group));
    if (!IN_MULTICAST(ntohl(group.imr_multiaddr.s_addr))) return WSAEADDRNOTAVAIL;
    const u32 error = change_membership_v4(fd, join, group);
    return error == WSAEADDRINUSE ? WSAEINVAL : error;
}

} // namespace vitreo::winapi::ws2_32
