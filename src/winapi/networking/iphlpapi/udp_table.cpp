/// @file udp_table.cpp
/// @brief GetExtendedUdpTable: the host's UDP endpoints in MIB_UDPTABLE_* form.
///
/// Contract: Learn (iphlpapi.h GetExtendedUdpTable, udpmib.h) plus
/// tools/oracle_probe/net_staples_probe (tests/oracle_data/
/// net_staples_probe{32,64}.expected, "GetExtendedUdpTable" and the udp
/// layout lines; x86 = x64):
///   - ulAf other than AF_INET / AF_INET6, or a TableClass above
///     UDP_TABLE_OWNER_MODULE: ERROR_INVALID_PARAMETER, *pdwSize untouched.
///     A NULL pdwSize: ERROR_INVALID_PARAMETER. Reserved is ignored.
///   - Both families support all three classes (MIB_UDPTABLE, MIB_UDP6TABLE,
///     ..._OWNER_PID, ..._OWNER_MODULE).
///   - A NULL table or a short *pdwSize: ERROR_INSUFFICIENT_BUFFER with the
///     needed size; the buffer is not written.
///   - bOrder sorts by local address, local scope id, local port (Learn).
///   - Ports are in network byte order in the low 16 bits, high bits zero.

#include "iphlpapi_internal.hpp"
#include "ipc/process_registry.hpp"

namespace vitreo::winapi::inline iphlpapi {

namespace {

// UDP_TABLE_CLASS (iprtrmib.h).
constexpr u32 UDP_TABLE_BASIC = 0;
constexpr u32 UDP_TABLE_OWNER_PID = 1;
constexpr u32 UDP_TABLE_OWNER_MODULE = 2;

// udpmib.h layouts, identical on x86 and x64 (net_staples_probe sizeof/off
// lines; checked by the IphlpapiUdpLayout test).
constexpr u32 kUdpTableHeader = 4;          // dwNumEntries
constexpr u32 kUdpRowSize = 8;              // MIB_UDPROW
constexpr u32 kUdpRowOwnerPidSize = 12;     // MIB_UDPROW_OWNER_PID
constexpr u32 kUdp6RowSize = 24;            // MIB_UDP6ROW
constexpr u32 kUdp6RowOwnerPidSize = 28;    // MIB_UDP6ROW_OWNER_PID
constexpr u32 kUdp6ScopeOffset = 16;
constexpr u32 kUdp6PortOffset = 20;
constexpr u32 kUdp6PidOffset = 24;

struct UdpEndpoint {
    u16 family = 0;
    std::array<u8, 16> local{};   // network order (IPv4 in bytes 0..3)
    u32 local_scope = 0;
    u32 local_port = 0;           // network byte order in the low 16 bits
    u32 owning_pid = 0;           // host pid
};

#ifdef __APPLE__
/// Every UDP socket on the host with a local binding. AF_INET6 sockets carry
/// their IPv4 binding v4-mapped when they are IPv4-only on a dual stack.
[[nodiscard]] std::vector<UdpEndpoint> collect_udp_endpoints() {
    std::vector<UdpEndpoint> rows;
    int hint = proc_listpids(PROC_ALL_PIDS, 0, nullptr, 0);
    if (hint <= 0) return rows;
    std::vector<pid_t> pids(static_cast<usize>(hint) / sizeof(pid_t) + 16);
    const int nbytes = proc_listpids(PROC_ALL_PIDS, 0, pids.data(),
                                     static_cast<int>(pids.size() * sizeof(pid_t)));
    if (nbytes <= 0) return rows;
    const int npids = nbytes / static_cast<int>(sizeof(pid_t));
    for (int i = 0; i < npids; ++i) {
        const pid_t pid = pids[static_cast<usize>(i)];
        if (pid <= 0) continue;
        int fd_bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, nullptr, 0);
        if (fd_bytes <= 0) continue;
        std::vector<proc_fdinfo> fds(static_cast<usize>(fd_bytes) / sizeof(proc_fdinfo) + 4);
        fd_bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds.data(),
                                static_cast<int>(fds.size() * sizeof(proc_fdinfo)));
        if (fd_bytes <= 0) continue;
        const int nfd = fd_bytes / static_cast<int>(sizeof(proc_fdinfo));
        for (int j = 0; j < nfd; ++j) {
            if (fds[static_cast<usize>(j)].proc_fdtype != PROX_FDTYPE_SOCKET) continue;
            socket_fdinfo si{};
            if (proc_pidfdinfo(pid, fds[static_cast<usize>(j)].proc_fd, PROC_PIDFDSOCKETINFO,
                               &si, sizeof(si)) <= 0) {
                continue;
            }
            if ((si.psi.soi_family != AF_INET && si.psi.soi_family != AF_INET6) ||
                si.psi.soi_kind != SOCKINFO_IN || si.psi.soi_protocol != IPPROTO_UDP) {
                continue;
            }
            const auto& in = si.psi.soi_proto.pri_in;
            UdpEndpoint row{};
            row.local_port = static_cast<u32>(in.insi_lport) & 0xFFFFu;
            row.owning_pid = static_cast<u32>(pid);
            if (si.psi.soi_family == AF_INET) {
                row.family = iphlp::kGuestAfInet;
                std::memcpy(row.local.data(), &in.insi_laddr.ina_46.i46a_addr4, 4);
            } else {
                row.family = iphlp::kGuestAfInet6;
                if ((in.insi_vflag & INI_IPV6) == 0) {
                    row.local[10] = row.local[11] = 0xFF;
                    std::memcpy(row.local.data() + 12, &in.insi_laddr.ina_46.i46a_addr4, 4);
                } else {
                    std::memcpy(row.local.data(), &in.insi_laddr.ina_6, 16);
                }
                if (row.local[0] == 0xFE && (row.local[1] & 0xC0) == 0x80) {
                    // KAME embeds the zone in bytes 2..3; Windows reports it
                    // as the scope id.
                    const u32 embedded = (static_cast<u32>(row.local[2]) << 8) | row.local[3];
                    row.local[2] = row.local[3] = 0;
                    row.local_scope = embedded ? embedded : in.insi_v6.in6_ifindex;
                }
            }
            rows.push_back(row);
        }
    }
    return rows;
}
#else
[[nodiscard]] std::vector<UdpEndpoint> collect_udp_endpoints() { return {}; }
#endif

}  // namespace

void IphlpapiManager::impl_GetExtendedUdpTable(Marshaler& m) {
    // DWORD GetExtendedUdpTable(PVOID pUdpTable, PDWORD pdwSize, BOOL bOrder,
    //                           ULONG ulAf, UDP_TABLE_CLASS TableClass, ULONG Reserved)
    // Reserved is ignored (udp reserved-1).
    udp_table(m, m.arg_ptr(0), m.arg_ptr(1), m.arg32(2) != 0, m.arg32(3), m.arg32(4));
}

void IphlpapiManager::impl_GetUdpTable(Marshaler& m) {
    // DWORD GetUdpTable(PMIB_UDPTABLE, PULONG SizePointer, BOOL Order)
    // iphlp_legacy_probe: the checks and the rows of the BASIC class.
    udp_table(m, m.arg_ptr(0), m.arg_ptr(1), m.arg32(2) != 0, iphlp::kGuestAfInet,
              UDP_TABLE_BASIC);
}

void IphlpapiManager::udp_table(Marshaler& m, GuestAddr table, GuestAddr size_ptr, bool order,
                                u32 af, u32 table_class) {
    const auto capacity = read_size(m, size_ptr);
    if (!capacity) { m.set_return(ERROR_INVALID_PARAMETER); return; }
    if ((af != iphlp::kGuestAfInet && af != iphlp::kGuestAfInet6) ||
        table_class > UDP_TABLE_OWNER_MODULE) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    if (table_class == UDP_TABLE_OWNER_MODULE) {
        // MIB_UDPROW_OWNER_MODULE carries the socket's creation time and the
        // owning module's tag, which the host does not record per socket.
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED iphlpapi!GetExtendedUdpTable: UDP_TABLE_OWNER_MODULE (per-socket creation time and owning module)\n");
        });
        m.set_return(ERROR_NOT_SUPPORTED);
        return;
    }

    auto rows = collect_udp_endpoints();
    std::erase_if(rows, [&](const UdpEndpoint& r) { return r.family != af; });
    if (m_pid_allowlist_provider) {
        auto allow = m_pid_allowlist_provider();
        allow.insert(static_cast<u32>(::getpid()));
        std::erase_if(rows, [&](const UdpEndpoint& r) { return allow.count(r.owning_pid) == 0; });
    }
    if (order) {
        const auto port = [](u32 p) { return static_cast<u16>(((p & 0xFFu) << 8) | ((p >> 8) & 0xFFu)); };
        std::stable_sort(rows.begin(), rows.end(), [&](const UdpEndpoint& a, const UdpEndpoint& b) {
            if (a.local != b.local) return a.local < b.local;
            if (a.local_scope != b.local_scope) return a.local_scope < b.local_scope;
            return port(a.local_port) < port(b.local_port);
        });
    }
    const bool v6 = af == iphlp::kGuestAfInet6;
    const bool with_pid = table_class == UDP_TABLE_OWNER_PID;
    const u32 row_size = v6 ? (with_pid ? kUdp6RowOwnerPidSize : kUdp6RowSize)
                            : (with_pid ? kUdpRowOwnerPidSize : kUdpRowSize);
    const u32 need = kUdpTableHeader + static_cast<u32>(rows.size()) * row_size;
    (void)m.write_u32(size_ptr, need);
    winapi::set_last_error(NO_ERROR);
    if (table == 0 || *capacity < need) {
        m.set_return(ERROR_INSUFFICIENT_BUFFER);
        return;
    }
    std::vector<u8> image(need, 0);
    const u32 count = static_cast<u32>(rows.size());
    std::memcpy(image.data(), &count, 4);
    for (usize i = 0; i < rows.size(); ++i) {
        u8* row = image.data() + kUdpTableHeader + i * row_size;
        const UdpEndpoint& r = rows[i];
        const auto put = [&](u32 off, u32 value) { std::memcpy(row + off, &value, 4); };
        const u32 windows_pid = ipc::windows_process_id_for_host(r.owning_pid);
        const u32 published_pid = windows_pid != 0 ? windows_pid : r.owning_pid;
        if (v6) {
            std::memcpy(row, r.local.data(), 16);
            put(kUdp6ScopeOffset, r.local_scope);
            put(kUdp6PortOffset, r.local_port);
            if (with_pid) put(kUdp6PidOffset, published_pid);
        } else {
            std::memcpy(row, r.local.data(), 4);
            put(4, r.local_port);
            if (with_pid) put(8, published_pid);
        }
    }
    if (m.memory().write_bytes(table, image.data(), image.size()).is_err()) {
        m.set_return(ERROR_INVALID_PARAMETER);
        return;
    }
    m.set_return(NO_ERROR);
}

} // namespace vitreo::winapi::iphlpapi
