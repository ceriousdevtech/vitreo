// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "winapi/networking/host_routing.hpp"

#include <memory>

namespace vitreo::ipc { class SharedMemory; }
namespace vitreo::winapi::iphlp { struct Snapshot; }

namespace vitreo::winapi::networking {

// The capsule owns the timestamps and policy for the native routes it
// admits. The Darwin inventory remains authoritative for forwarding identity.
class Ipv6RouteProjection {
public:
    Ipv6RouteProjection(std::span<const HostRoute> routes, const iphlp::Snapshot& interfaces);
    [[nodiscard]] std::optional<RouteEntry> describe(const HostRoute& native) const;

private:
    struct Admission {
        RouteEntry row;
        std::shared_ptr<ipc::SharedMemory> shared;
        u64 installed_ms;
        bool scoped;
        bool via_gateway;
    };
    std::vector<Admission> m_routes;
};

} // namespace vitreo::winapi::networking
