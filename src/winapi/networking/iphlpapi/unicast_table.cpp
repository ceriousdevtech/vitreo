/// @file unicast_table.cpp
/// @brief GetUnicastIpAddressTable: the machine's own addresses.

#include "iphlpapi_internal.hpp"

#include <sys/sysctl.h>

namespace vitreo::winapi::inline iphlpapi {

namespace {

// MIB_UNICASTIPADDRESS_ROW, the same on x86 and x64 (iphlp_legacy_probe
// unicast_layout).
struct UnicastRow {
    std::array<u8, 28> address{};  // SOCKADDR_INET
    u32 address_padding = 0;
    u64 luid = 0;
    u32 index = 0;
    u32 prefix_origin = 0;
    u32 suffix_origin = 0;
    u32 valid_lifetime = 0;
    u32 preferred_lifetime = 0;
    u8 on_link_prefix_length = 0;
    u8 skip_as_source = 0;
    u16 padding = 0;
    u32 dad_state = 0;
    u32 scope_id = 0;
    u64 created = 0;               // FILETIME
};
static_assert(sizeof(UnicastRow) == 80 && offsetof(UnicastRow, luid) == 32 &&
              offsetof(UnicastRow, valid_lifetime) == 52 &&
              offsetof(UnicastRow, on_link_prefix_length) == 60 &&
              offsetof(UnicastRow, dad_state) == 64 && offsetof(UnicastRow, scope_id) == 68 &&
              offsetof(UnicastRow, created) == 72);

/// Seconds since 1970 at which the host started: it does not record when an
/// address was added.
i64 boot_time() {
    timeval boot{};
    usize size = sizeof(boot);
    int name[] = {CTL_KERN, KERN_BOOTTIME};
    return ::sysctl(name, 2, &boot, &size, nullptr, 0) == 0 ? boot.tv_sec : 0;
}

UnicastRow unicast_row(const iphlp::HostInterface& iface, const iphlp::UnicastAddress& unicast,
                       i64 boot) {
    UnicastRow row;
    const auto put = [&](usize at, const void* value, usize size) {
        std::memcpy(row.address.data() + at, value, size);
    };
    put(0, &unicast.address.family, 2);
    if (unicast.address.is_v4()) {
        put(4, unicast.address.bytes.data(), 4);
    } else {
        put(8, unicast.address.bytes.data(), 16);
        put(24, &unicast.address.scope_id, 4);
        row.scope_id = unicast.address.scope_id;
    }
    row.luid = iface.luid;
    row.index = iface.index;
    row.prefix_origin = unicast.prefix_origin;
    row.suffix_origin = unicast.suffix_origin;
    row.valid_lifetime = unicast.valid_lifetime;
    row.preferred_lifetime = unicast.preferred_lifetime;
    row.on_link_prefix_length = unicast.prefix_length;
    row.dad_state = unicast.dad_state;
    const bool leased = unicast.address.is_v4() && iface.dhcp_enabled && iface.lease_obtained > 0;
    constexpr i64 kUnixEpoch = 11644473600;  // seconds from 1601 to 1970
    row.created = static_cast<u64>((leased ? iface.lease_obtained : boot) + kUnixEpoch) * 10'000'000u;
    return row;
}

} // namespace

void IphlpapiManager::impl_GetUnicastIpAddressTable(Marshaler& m) {
    const u16 family = static_cast<u16>(m.arg(0));
    const GuestAddr out = m.arg_ptr(1);
    if ((family != 0 && family != iphlp::kGuestAfInet && family != iphlp::kGuestAfInet6) ||
        !guest_writable(m, out, m.cpu_is_64bit() ? 8 : 4)) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    const auto snapshot = iphlp::snapshot_host_interfaces(iphlp::SnapshotDetail::Full);
    if (!snapshot.ok || m_heap == nullptr) {
        m.set_return(ERROR_NOT_ENOUGH_MEMORY_CODE);
        return;
    }
    // IPv4 rows go first (unicast: v4_first=1).
    std::vector<UnicastRow> rows;
    const i64 boot = boot_time();
    for (const u16 each : {iphlp::kGuestAfInet, iphlp::kGuestAfInet6}) {
        if (family != 0 && family != each) continue;
        for (const auto& iface : snapshot.interfaces) {
            for (const auto& unicast : iface.unicast) {
                if (unicast.address.family == each) rows.push_back(unicast_row(iface, unicast, boot));
            }
        }
    }
    if (rows.empty()) {
        m.set_return(ERROR_NOT_FOUND);  // Learn: no unicast IP address entries
        return;
    }
    const usize bytes = rows.size() * sizeof(UnicastRow);
    const u64 heap = m_heap->get_process_heap();
    const GuestAddr table = m_heap->heap_alloc(heap, 0, 8 + bytes);
    if (table == 0) {
        m.set_return(ERROR_NOT_ENOUGH_MEMORY_CODE);
        return;
    }
    if (m.write_u64(table, rows.size()).is_err() ||
        m.memory().write_bytes(table + 8, reinterpret_cast<const u8*>(rows.data()), bytes).is_err() ||
        m.write_ptr(out, table).is_err()) {
        (void)m_heap->heap_free(heap, 0, table);
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    m.set_return(NO_ERROR);
}

} // namespace vitreo::winapi::iphlpapi
