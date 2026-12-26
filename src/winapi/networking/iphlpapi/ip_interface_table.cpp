/// @file ip_interface_table.cpp
/// @brief GetIpInterfaceTable: one MIB_IPINTERFACE_ROW per (family, interface).
///
/// Contract: Learn (netioapi.h GetIpInterfaceTable, MIB_IPINTERFACE_ROW) plus
/// tools/oracle_probe/net_staples_probe (tests/oracle_data/
/// net_staples_probe{32,64}.expected, "GetIpInterfaceTable" and the
/// MIB_IPINTERFACE_* layout lines; x86 = x64):
///   - Family other than AF_UNSPEC / AF_INET / AF_INET6, or a NULL Table:
///     ERROR_INVALID_PARAMETER, *Table untouched. The last error is cleared on
///     every return.
///   - The table is allocated for the caller (FreeMibTable): NumEntries, the
///     rows at offset 8, 168 bytes each. AF_UNSPEC lists the IPv4 rows, then
///     the IPv6 rows, each by ascending InterfaceIndex. No row:
///     ERROR_NOT_FOUND.
///   - An IP interface exists while the host interface carries an address of
///     that family (the same rule NotifyIpInterfaceChange reports).
///   - Field values: Windows' defaults for the family as the probe reads them
///     (router advertisement 200/600 ms, router discovery DHCP for IPv4 and
///     enabled for IPv6, DAD 3 / 1 transmits, base reachable 30000 ms,
///     retransmit 1000 ms, PMTU timeout 600000 ms, link-local delayed with a
///     6500 ms timeout for IPv4 and always-on for IPv6, site prefix 64,
///     automatic metric, MTU (loopback 0xFFFFFFFF), Connected = operational).
///     The loopback interface has no neighbor or router discovery, no NUD and
///     no DAD; its offload flags are the measured loopback ones. Host
///     interfaces report no offload: the guest does not talk to NDIS.

#include "iphlpapi_internal.hpp"

namespace vitreo::winapi::inline iphlpapi {

namespace {

constexpr u16 kAfUnspec = 0;
constexpr usize kIpInterfaceTableHeader = 8;   // MIB_IPINTERFACE_TABLE.Table
constexpr usize kIpInterfaceRowBytes = 168;    // sizeof(MIB_IPINTERFACE_ROW)

// NL_ROUTER_DISCOVERY_BEHAVIOR / NL_LINK_LOCAL_ADDRESS_BEHAVIOR (nldef.h).
constexpr u32 kRouterDiscoveryEnabled = 1;
constexpr u32 kRouterDiscoveryDhcp = 2;
constexpr u32 kLinkLocalDelayed = 1;
constexpr u32 kLinkLocalAlwaysOn = 2;

// NL_INTERFACE_OFFLOAD_ROD bits the loopback rows report (probe ipif
// loopback txoff/rxoff).
constexpr u8 kLoopbackTxOffloadV4 = 0x1C;
constexpr u8 kLoopbackTxOffloadV6 = 0x3C;
constexpr u8 kLoopbackRxOffload = 0x1C;

std::array<u8, kIpInterfaceRowBytes> ip_interface_row(const iphlp::HostInterface& iface,
                                                      u16 family) {
    std::array<u8, kIpInterfaceRowBytes> row{};
    const auto put8 = [&](usize at, u8 v) { row[at] = v; };
    const auto put32 = [&](usize at, u32 v) { std::memcpy(row.data() + at, &v, 4); };
    const bool v4 = family == iphlp::kGuestAfInet;
    const bool loop = iface.loopback;
    std::memcpy(row.data() + 0, &family, 2);                 // Family
    std::memcpy(row.data() + 8, &iface.luid, 8);             // InterfaceLuid
    put32(16, iface.index);                                  // InterfaceIndex
    // MaxReassemblySize (20) and InterfaceIdentifier (24): reserved, zero.
    put32(32, 200);                                          // MinRouterAdvertisementInterval
    put32(36, 600);                                          // MaxRouterAdvertisementInterval
    // AdvertisingEnabled, ForwardingEnabled, WeakHostSend, WeakHostReceive: 0.
    put8(44, 1);                                             // UseAutomaticMetric
    put8(45, loop ? 0 : 1);                                  // UseNeighborUnreachabilityDetection
    put8(46, v4 ? 1 : 0);                                    // ManagedAddressConfigurationSupported
    put8(47, v4 ? 1 : 0);                                    // OtherStatefulConfigurationSupported
    // AdvertiseDefaultRoute (48): 0.
    put32(52, v4 ? kRouterDiscoveryDhcp : kRouterDiscoveryEnabled);
    put32(56, loop ? 0 : (v4 ? 3u : 1u));                    // DadTransmits
    put32(60, 30000);                                        // BaseReachableTime
    put32(64, 1000);                                         // RetransmitTime
    put32(68, 600000);                                       // PathMtuDiscoveryTimeout
    put32(72, v4 ? kLinkLocalDelayed : kLinkLocalAlwaysOn);  // LinkLocalAddressBehavior
    put32(76, v4 ? 6500u : 0u);                              // LinkLocalAddressTimeout
    const auto zones = iface.zone_indices();
    for (usize z = 0; z < zones.size(); ++z) put32(80 + z * 4, zones[z]);
    put32(144, 64);                                          // SitePrefixLength
    put32(148, v4 ? iface.ipv4_metric : iface.ipv6_metric);  // Metric
    put32(152, loop ? 0xFFFFFFFFu : iface.ip_mtu);           // NlMtu
    put8(156, iface.oper_status == kIfOperStatusUp ? 1 : 0); // Connected
    // SupportsWakeUpPatterns (157): 0.
    put8(158, loop ? 0 : 1);                                 // SupportsNeighborDiscovery
    put8(159, loop ? 0 : 1);                                 // SupportsRouterDiscovery
    // ReachableTime: RFC 4861 6.3.2 draws it from [0.5, 1.5] x BaseReachableTime.
    put32(160, 15000u + static_cast<u32>((iface.index * 2654435761u) % 30001u));
    put8(164, loop ? (v4 ? kLoopbackTxOffloadV4 : kLoopbackTxOffloadV6) : 0);
    put8(165, loop ? kLoopbackRxOffload : 0);
    // DisableDefaultRoutes (166): 0.
    return row;
}

}  // namespace

void IphlpapiManager::impl_GetIpInterfaceTable(Marshaler& m) {
    const u16 family = static_cast<u16>(m.arg(0));
    const GuestAddr out = m.arg_ptr(1);
    const bool wide = m.cpu_is_64bit();
    winapi::set_last_error(NO_ERROR);
    if ((family != kAfUnspec && family != iphlp::kGuestAfInet && family != iphlp::kGuestAfInet6) ||
        out == 0 || !m.memory().guest_can_write(out, wide ? 8 : 4)) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    if (!m_heap) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED iphlpapi!GetIpInterfaceTable: no process heap is configured for the table\n");
        });
        m.set_return(ERROR_NOT_ENOUGH_MEMORY_CODE);
        return;
    }
    const auto snapshot = iphlp::snapshot_host_interfaces(iphlp::SnapshotDetail::Full);
    if (!snapshot.ok) { m.set_return(ERROR_NOT_ENOUGH_MEMORY_CODE); return; }
    std::vector<std::array<u8, kIpInterfaceRowBytes>> rows;
    for (const u16 f : {iphlp::kGuestAfInet, iphlp::kGuestAfInet6}) {
        if (family != kAfUnspec && family != f) continue;
        for (const auto& iface : snapshot.interfaces) {   // ordered by index
            const bool bound = std::any_of(iface.unicast.begin(), iface.unicast.end(),
                                           [&](const auto& u) { return u.address.family == f; });
            if (bound) rows.push_back(ip_interface_row(iface, f));
        }
    }
    if (rows.empty()) {
        m.set_return(ERROR_NOT_FOUND);
        return;
    }
    std::vector<u8> image(kIpInterfaceTableHeader + rows.size() * kIpInterfaceRowBytes, 0);
    const u32 count = static_cast<u32>(rows.size());
    std::memcpy(image.data(), &count, 4);
    for (usize i = 0; i < rows.size(); ++i) {
        std::memcpy(image.data() + kIpInterfaceTableHeader + i * kIpInterfaceRowBytes,
                    rows[i].data(), kIpInterfaceRowBytes);
    }
    const u64 table = m_heap->heap_alloc(m_heap->get_process_heap(), 0, image.size());
    if (table == 0) { m.set_return(ERROR_NOT_ENOUGH_MEMORY_CODE); return; }
    if (m.memory().write_bytes(table, image.data(), image.size()).is_err() ||
        m.write_ptr(out, table).is_err()) {
        (void)m_heap->heap_free(m_heap->get_process_heap(), 0, table);
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    m.set_return(NO_ERROR);
}

} // namespace vitreo::winapi::iphlpapi
