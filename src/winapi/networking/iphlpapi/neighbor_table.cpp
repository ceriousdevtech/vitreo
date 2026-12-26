/// @file neighbor_table.cpp
/// @brief GetIpNetTable and SendARP: the host's ARP cache.

#include "iphlpapi_internal.hpp"

#include <netinet/if_ether.h>
#include <sys/sysctl.h>

namespace vitreo::winapi::inline iphlpapi {

namespace {

constexpr u32 ERROR_BAD_NET_NAME = 67;
// MIB_IPNET_TYPE (ipmib.h)
constexpr u32 kNetTypeInvalid = 2, kNetTypeDynamic = 3, kNetTypeStatic = 4;

/// MIB_IPNETROW, the same on x86 and x64 (iphlp_legacy_probe sizes).
struct NeighborRow {
    u32 index = 0;
    u32 physical_size = 0;
    std::array<u8, 8> physical{};
    u32 address = 0;  // network order
    u32 type = kNetTypeInvalid;
};
static_assert(sizeof(NeighborRow) == 24 && offsetof(NeighborRow, address) == 16);

/// The IPv4 neighbours the host knows, or asks for at the moment.
std::vector<NeighborRow> neighbors() {
    int name[] = {CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_FLAGS, RTF_LLINFO};
    std::vector<u8> bytes;
    for (int attempt = 0; attempt < 4; ++attempt) {
        usize size = 0;
        if (::sysctl(name, 6, nullptr, &size, nullptr, 0) != 0 || size == 0) return {};
        bytes.resize(size + size / 8 + 512);  // it may grow in between
        size = bytes.size();
        if (::sysctl(name, 6, bytes.data(), &size, nullptr, 0) == 0) {
            bytes.resize(size);
            break;
        }
        bytes.clear();
        if (errno != ENOMEM) return {};
    }
    std::vector<NeighborRow> rows;
    for (usize at = 0; at + sizeof(rt_msghdr) <= bytes.size();) {
        rt_msghdr header;
        std::memcpy(&header, bytes.data() + at, sizeof(header));
        if (header.rtm_msglen < sizeof(header) || at + header.rtm_msglen > bytes.size()) break;
        const u8* const entry = bytes.data() + at;
        const usize entry_size = header.rtm_msglen;
        at += header.rtm_msglen;
        // The destination and then its link address follow the header.
        usize next = sizeof(header);
        sockaddr_in address{};
        if (next + sizeof(address) > entry_size) continue;
        std::memcpy(&address, entry + next, sizeof(address));
        next += (std::max<usize>(address.sin_len, 4) + 3) & ~usize{3};
        sockaddr_dl link{};
        constexpr usize kLinkHeader = offsetof(sockaddr_dl, sdl_data);
        if (address.sin_family != AF_INET || next + kLinkHeader > entry_size) continue;
        std::memcpy(&link, entry + next, kLinkHeader);
        const usize physical = next + kLinkHeader + link.sdl_nlen;
        if (link.sdl_family != AF_LINK || physical + link.sdl_alen > entry_size) continue;
        NeighborRow row;
        row.index = header.rtm_index;
        row.address = address.sin_addr.s_addr;
        if (link.sdl_alen != 0 && link.sdl_alen <= row.physical.size()) {
            row.physical_size = link.sdl_alen;
            std::memcpy(row.physical.data(), entry + physical, link.sdl_alen);
            row.type = header.rtm_rmx.rmx_expire != 0 ? kNetTypeDynamic : kNetTypeStatic;
        }
        rows.push_back(row);
    }
    return rows;
}

/// Make the host ask who has @p address: only a datagram to it does that.
void ask_for(u32 address) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    sockaddr_in to{};
    to.sin_len = sizeof(to);
    to.sin_family = AF_INET;
    to.sin_port = htons(9);  // discard
    to.sin_addr.s_addr = address;
    (void)::sendto(fd, "", 0, MSG_DONTWAIT, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
    ::close(fd);
}

} // namespace

void IphlpapiManager::impl_GetIpNetTable(Marshaler& m) {
    // DWORD GetIpNetTable(PMIB_IPNETTABLE, PULONG SizePointer, BOOL Order)
    const GuestAddr table = m.arg_ptr(0), size_ptr = m.arg_ptr(1);
    const auto capacity = read_size(m, size_ptr);
    if (!capacity) { m.set_return(ERROR_INVALID_PARAMETER); return; }
    auto rows = neighbors();
    if (rows.empty()) { m.set_return(ERROR_NO_DATA); return; }  // Learn
    if (m.arg32(2) != 0) {
        std::ranges::stable_sort(rows, {}, [](const NeighborRow& row) {
            return std::array<u32, 2>{row.index, ntohl(row.address)};
        });
    }
    const u32 count = static_cast<u32>(rows.size());
    const u32 need = 4 + count * static_cast<u32>(sizeof(NeighborRow));
    winapi::set_last_error(NO_ERROR);
    if (table == 0 || *capacity < need) {
        (void)m.write_u32(size_ptr, need);
        m.set_return(ERROR_INSUFFICIENT_BUFFER);
        return;
    }
    const bool written =
        m.write_u32(table, count).is_ok() &&
        m.memory().write_bytes(table + 4, reinterpret_cast<const u8*>(rows.data()), need - 4).is_ok();
    m.set_return(written ? NO_ERROR : ERROR_INVALID_PARAMETER);
}

void IphlpapiManager::impl_SendARP(Marshaler& m) {
    // DWORD SendARP(IPAddr DestIP, IPAddr SrcIP, PVOID pMacAddr, PULONG PhyAddrLen)
    // iphlp_legacy_probe arp_*.
    const u32 to = m.arg32(0), from = m.arg32(1);
    const GuestAddr mac_ptr = m.arg_ptr(2), length_ptr = m.arg_ptr(3);
    const auto capacity = read_size(m, length_ptr);
    if (!capacity || mac_ptr == 0) { m.set_return(ERROR_INVALID_PARAMETER); return; }
    const auto finish = [&](u32 error, const u8* mac, u32 size) {
        if (error == NO_ERROR && size > *capacity) {
            error = ERROR_BUFFER_OVERFLOW;  // arp_short
            size = 0;
        }
        if (size != 0 && m.memory().write_bytes(mac_ptr, mac, size).is_err()) {
            error = ERROR_INVALID_PARAMETER;
        }
        (void)m.write_u32(length_ptr, size);
        m.set_return(error);
    };
    if (to == 0) return finish(ERROR_INVALID_PARAMETER, nullptr, 0);
    const auto snapshot = iphlp::snapshot_host_interfaces(iphlp::SnapshotDetail::Identity);
    const iphlp::HostInterface* link = nullptr;
    bool from_exists = from == 0;
    for (const auto& iface : snapshot.interfaces) {
        for (const auto& unicast : iface.unicast) {
            if (!unicast.address.is_v4()) continue;
            const u32 own = unicast.address.v4_network_order();
            from_exists |= own == from;
            if (own == to || (iface.loopback && (ntohl(to) >> 24) == IN_LOOPBACKNET)) {
                // arp_own; arp_loopback has no physical address.
                return finish(NO_ERROR, iface.mac.data(),
                              iface.loopback ? 0 : static_cast<u32>(iface.mac.size()));
            }
            const u32 mask = unicast.prefix_length == 0
                                 ? 0 : htonl(~u32{0} << (32 - std::min<u32>(unicast.prefix_length, 32)));
            if (mask != 0 && ((own ^ to) & mask) == 0 && !iface.mac.empty()) link = &iface;
        }
    }
    if (!from_exists) return finish(ERROR_NOT_FOUND, nullptr, 0);        // arp_bad_source
    if (link == nullptr) return finish(ERROR_BAD_NET_NAME, nullptr, 0);  // arp_off_link

    const auto known = [&]() -> std::optional<NeighborRow> {
        for (const auto& row : neighbors()) {
            if (row.address == to && row.physical_size != 0) return row;
        }
        return std::nullopt;
    };
    auto row = known();
    if (!row) {
        ask_for(to);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!row && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            row = known();
        }
    }
    if (!row) return finish(ERROR_BAD_NET_NAME, nullptr, 0);  // Learn: no answer
    finish(NO_ERROR, row->physical.data(), row->physical_size);
}

} // namespace vitreo::winapi::iphlpapi
