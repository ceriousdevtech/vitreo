// SPDX-License-Identifier: LGPL-2.1-only

/// @file ws2_net_record.cpp
/// @brief Describes each Winsock call for the network call recorder: which
///        argument is the socket, the address, the byte count, and which
///        result means failure.
///
/// Only numbers leave this file. An address is reduced to its port and class
/// (net_recorder.hpp), and an option value is recorded only when it is not an
/// address.

#include "winapi/networking/ws2_32/ws2_net_record.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/networking/ws2_32/ws2_32.hpp"
#include "winapi/networking/ws2_32/ws2_32_internal.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include <sys/socket.h>

namespace vitreo::winapi::inline ws2_32 {

using networking::NetOutcome;
using networking::NetRecord;
using networking::NetRecorder;
using networking::NetStopwatch;

namespace {

/// Argument layouts and result conventions of the recorded exports.
enum class Shape : u8 {
    Socket,        // SOCKET f(af, type, protocol, ...)
    Accept,        // SOCKET f(s, addr*, addrlen*, ...)
    Name,          // int f(s, addr, len, ...): bind, connect, ConnectEx
    NameOut,       // int f(s, addr*, len*): getsockname, getpeername
    Lifecycle,     // int f(s, number): listen, shutdown, closesocket
    Option,        // int f(s, level, name, value*, len or len*)
    IoctlSocket,   // int f(s, cmd, argp)
    WsaIoctl,      // int f(s, code, in, inlen, out, outlen, returned*, ov, cr)
    Transfer,      // int f(s, buf, len, flags): send, recv; returns bytes
    TransferName,  // int f(s, buf, len, flags, addr, len): sendto, recvfrom
    WsaTransfer,   // int f(s, bufs, n, bytes*, flags, ov, cr)
    WsaTransferName,  // int f(s, bufs, n, bytes*, flags, addr, len, ov, cr)
    WsaMessage,    // WSASendMsg(s, msg, flags, bytes*, ov, cr); WSARecvMsg(s, msg, bytes*, ov, cr)
    Select,        // int select(n, r, w, e, timeout*)
    Poll,          // int WSAPoll(fds, n, timeout)
    WaitEvents,    // DWORD WSAWaitForMultipleEvents(n, handles, all, timeout, alertable)
    EventSelect,   // int f(s, target, [message,] mask)
    EnumEvents,    // int WSAEnumNetworkEvents(s, event, events*)
    OverlappedResult,  // BOOL WSAGetOverlappedResult(s, ov, bytes*, wait, flags*)
    Lookup,        // int f(...): 0 or the error
    LookupPointer, // pointer f(...): NULL is failure
    Plain,         // int f(...): 0 or SOCKET_ERROR
};

struct Recorded {
    std::string_view name;
    Shape shape;
};

constexpr Recorded kRecorded[] = {
    {"socket", Shape::Socket},
    {"WSASocketA", Shape::Socket},
    {"WSASocketW", Shape::Socket},
    {"accept", Shape::Accept},
    {"WSAAccept", Shape::Accept},
    {"bind", Shape::Name},
    {"connect", Shape::Name},
    {"WSAConnect", Shape::Name},
    {"ConnectEx", Shape::Name},
    {"getsockname", Shape::NameOut},
    {"getpeername", Shape::NameOut},
    {"listen", Shape::Lifecycle},
    {"shutdown", Shape::Lifecycle},
    {"closesocket", Shape::Lifecycle},
    {"WSASendDisconnect", Shape::Lifecycle},
    {"DisconnectEx", Shape::Lifecycle},
    {"setsockopt", Shape::Option},
    {"getsockopt", Shape::Option},
    {"ioctlsocket", Shape::IoctlSocket},
    {"WSAIoctl", Shape::WsaIoctl},
    {"send", Shape::Transfer},
    {"recv", Shape::Transfer},
    {"sendto", Shape::TransferName},
    {"recvfrom", Shape::TransferName},
    {"WSASend", Shape::WsaTransfer},
    {"WSARecv", Shape::WsaTransfer},
    {"WSASendTo", Shape::WsaTransferName},
    {"WSARecvFrom", Shape::WsaTransferName},
    {"WSASendMsg", Shape::WsaMessage},
    {"WSARecvMsg", Shape::WsaMessage},
    {"select", Shape::Select},
    {"WSAPoll", Shape::Poll},
    {"WSAWaitForMultipleEvents", Shape::WaitEvents},
    {"WSAEventSelect", Shape::EventSelect},
    {"WSAAsyncSelect", Shape::EventSelect},
    {"WSAEnumNetworkEvents", Shape::EnumEvents},
    {"WSAGetOverlappedResult", Shape::OverlappedResult},
    {"getaddrinfo", Shape::Lookup},
    {"GetAddrInfoW", Shape::Lookup},
    {"GetAddrInfoExW", Shape::Lookup},
    {"GetAddrInfoExA", Shape::Lookup},
    {"GetAddrInfoExCancel", Shape::Lookup},
    {"getnameinfo", Shape::Lookup},
    {"GetNameInfoW", Shape::Lookup},
    {"gethostbyname", Shape::LookupPointer},
    {"gethostbyaddr", Shape::LookupPointer},
    {"WSAAsyncGetHostByName", Shape::LookupPointer},
    {"gethostname", Shape::Plain},
    {"GetHostNameW", Shape::Plain},
    {"WSACleanup", Shape::Plain},
    {"WSAStartup", Shape::Lookup},
    {"WSALookupServiceBeginW", Shape::Plain},
    {"WSALookupServiceNextW", Shape::Plain},
    {"WSADuplicateSocketA", Shape::Plain},
    {"WSADuplicateSocketW", Shape::Plain},
};

// Winsock numbers (winsock2.h, ws2ipdef.h, mswsock.h, mstcpip.h).
constexpr u32 kIpprotoIp = 0;
constexpr u32 kIpprotoIpv6 = 41;
constexpr u32 kIpMulticastIf = 9;
constexpr u32 kAddMembership = 12;   // IP_ADD_MEMBERSHIP, IPV6_ADD_MEMBERSHIP
constexpr u32 kDropMembership = 13;  // IP_DROP_MEMBERSHIP, IPV6_DROP_MEMBERSHIP
constexpr u32 kFionbio = 0x8004667E;
constexpr u32 kSioGetExtensionFunctionPointer = 0xC8000006;
constexpr u32 kSioKeepaliveVals = 0x98000004;
constexpr u32 kSioRoutingInterfaceQuery = 0xC8000014;
constexpr u32 kFdConnectAcceptClose = 0x08 | 0x10 | 0x20;
constexpr u32 kWaitTimeout = 258;
constexpr u32 kSocketError = 0xFFFFFFFFu;

struct Context {
    NetRecorder& recorder;
    Ws2Manager& mgr;
    std::string name;
    Shape shape;
    u32 arg_count;
};

/// Overlapped requests in flight: which call issued them. Bounded by the
/// number of OVERLAPPED addresses a guest uses; emptied when that is absurd.
struct Issued {
    std::mutex mutex;
    std::unordered_map<GuestAddr, const char*> calls;
};
Issued& issued() {
    static auto* const table = new Issued;  // used by detached threads until exit
    return *table;
}

thread_local std::optional<sockaddr_storage> t_completed_peer;

template <class... Args>
std::string numbers(const char* format, Args... args) {
    char text[160];
    std::snprintf(text, sizeof(text), format, args...);
    return text;
}

/// Handle and protocol of a live socket. Its local port stays out of the
/// record; only bind names the port the guest asked for.
void describe_socket(NetRecord& record, const Ws2Manager& mgr, u32 guest_socket) {
    record.socket = guest_socket;
    const int fd = mgr.get_native_fd(guest_socket);
    if (fd < 0) {
        record.proto = "none";
        return;
    }
    int type = 0;
    socklen_t length = sizeof(type);
    (void)::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length);
    sockaddr_storage local{};
    length = sizeof(local);
    (void)::getsockname(fd, reinterpret_cast<sockaddr*>(&local), &length);
    const bool v6 = local.ss_family == AF_INET6;
    if (local.ss_family == AF_UNIX) {
        record.proto = "unix";
    } else if (type == SOCK_STREAM) {
        record.proto = v6 ? "tcp6" : "tcp";
    } else if (type == SOCK_DGRAM) {
        record.proto = v6 ? "udp6" : "udp";
    } else {
        record.proto = "raw";
    }
}

void describe_peer(NetRecord& record, const sockaddr_storage& address) {
    record.remote_port = networking::address_port(address);
    record.address_class = networking::address_class(address);
}

/// The Windows sockaddr at @p address, or nothing.
std::optional<sockaddr_storage> guest_address(Marshaler& m, GuestAddr address, int length) {
    MappedSockaddr mapped;
    if (address == 0 || !read_win_sockaddr_mapped(m, address, length, mapped)) return std::nullopt;
    return mapped.ss;
}

void describe_guest_peer(NetRecord& record, Marshaler& m, GuestAddr address, int length) {
    if (const auto peer = guest_address(m, address, length)) describe_peer(record, *peer);
}

/// "value=0x1", an address class for the options that hold one, or the size.
std::string option_value(Marshaler& m, u32 level, u32 name, GuestAddr value, u32 length) {
    const auto class_at = [&](GuestAddr at) {
        sockaddr_storage ss{};
        ss.ss_family = AF_INET;
        reinterpret_cast<sockaddr_in&>(ss).sin_addr.s_addr = m.read_u32(at).value_or(0);
        return networking::address_class(ss);
    };
    if (value == 0) return numbers("value=null len=%u", length);
    if (level == kIpprotoIp && (name == kAddMembership || name == kDropMembership) && length >= 8) {
        return numbers("group=%s interface=%s", class_at(value), class_at(value + 4));
    }
    if (level == kIpprotoIp && name == kIpMulticastIf && length >= 4) {
        return numbers("interface=%s", class_at(value));
    }
    if (level == kIpprotoIpv6 && name == kAddMembership) return numbers("len=%u", length);
    switch (length) {
    case 1: return numbers("value=0x%x len=1", m.read_u8(value).value_or(0));
    case 2: return numbers("value=0x%x len=2", m.read_u16(value).value_or(0));
    case 4: return numbers("value=0x%x", m.read_u32(value).value_or(0));
    default: return numbers("len=%u", length);
    }
}

std::string ioctl_input(Marshaler& m, u32 code, GuestAddr in, u32 length) {
    if (in == 0 || length == 0) return "in=0";
    const auto word = [&](u32 index) { return m.read_u32(in + index * 4).value_or(0); };
    if (code == kSioGetExtensionFunctionPointer && length >= 16) return numbers("guid=%08x", word(0));
    if (code == kSioKeepaliveVals && length >= 12) return numbers("on=%u time=%u interval=%u", word(0), word(1), word(2));
    if (code == kSioRoutingInterfaceQuery) {
        const auto to = guest_address(m, in, static_cast<int>(length));
        return numbers("to=%s", to ? networking::address_class(*to) : "bad");
    }
    if (length == 4) return numbers("value=0x%x", word(0));
    if (length == 1) return numbers("value=0x%x", m.read_u8(in).value_or(0));
    return numbers("in=%u", length);
}

/// "3" for the count of a guest fd_set, "-" for none.
std::string set_size(Marshaler& m, GuestAddr set) {
    return set == 0 ? std::string("-") : std::to_string(m.read_u32(set).value_or(0));
}

/// OVERLAPPED argument index of an overlapped-capable call, or -1.
int overlapped_index(const Context& c) {
    switch (c.shape) {
    case Shape::WsaTransfer: return 5;
    case Shape::WsaTransferName: return 7;
    case Shape::WsaIoctl: return 7;
    case Shape::WsaMessage: return c.name == "WSASendMsg" ? 4 : 3;
    case Shape::Name: return c.name == "ConnectEx" ? 6 : -1;
    default: return -1;
    }
}

bool returns_bytes(Shape shape) { return shape == Shape::Transfer || shape == Shape::TransferName; }

/// What has to be read before the call runs.
void describe_before(const Context& c, Marshaler& m, const std::array<u64, 10>& a, NetRecord& r,
                     std::string& call) {
    const auto n = [&](usize i) { return static_cast<u32>(a[i]); };
    const auto p = [&](usize i) { return static_cast<GuestAddr>(a[i]); };
    const bool socket_first = c.shape != Shape::Socket && c.shape != Shape::Select && c.shape != Shape::Poll &&
                              c.shape != Shape::WaitEvents && c.shape != Shape::Lookup &&
                              c.shape != Shape::LookupPointer && c.shape != Shape::Plain;
    if (socket_first) describe_socket(r, c.mgr, n(0));

    switch (c.shape) {
    case Shape::Socket:
        r.every = true;
        r.detail = c.name == "socket"
                       ? numbers("af=%d type=%d protocol=%d", static_cast<int>(n(0)), static_cast<int>(n(1)), static_cast<int>(n(2)))
                       : numbers("af=%d type=%d protocol=%d info=%d flags=0x%x", static_cast<int>(n(0)),
                                 static_cast<int>(n(1)), static_cast<int>(n(2)), a[3] != 0 ? 1 : 0, n(5));
        break;
    case Shape::Name:
        r.every = true;
        if (c.name == "bind") {
            if (const auto local = guest_address(m, p(1), static_cast<int>(n(2)))) {
                r.local_port = networking::address_port(*local);
                r.address_class = networking::address_class(*local);
            }
        } else {
            describe_guest_peer(r, m, p(1), static_cast<int>(n(2)));
        }
        break;
    case Shape::Lifecycle:
        r.every = true;
        if (c.arg_count > 1 && c.name != "WSASendDisconnect") r.detail = numbers("arg=%d", static_cast<int>(n(1)));
        break;
    case Shape::Option:
        call += numbers("(0x%x,0x%x)", n(1), n(2));
        if (c.name == "setsockopt") {
            r.every = true;
            r.detail = option_value(m, n(1), n(2), p(3), n(4));
        }
        break;
    case Shape::IoctlSocket:
        call += numbers("(0x%x)", n(1));
        if (n(1) == kFionbio) {
            r.every = true;
            r.detail = numbers("value=0x%x", m.read_u32(p(2)).value_or(0));
        }
        break;
    case Shape::WsaIoctl:
        call += numbers("(0x%x)", n(1));
        r.every = true;
        r.detail = ioctl_input(m, n(1), p(2), n(3)) + numbers(" out=%u", n(5));
        break;
    case Shape::Transfer:
        r.detail = numbers("len=%d flags=0x%x", static_cast<int>(n(2)), n(3));
        break;
    case Shape::TransferName:
        r.detail = numbers("len=%d flags=0x%x", static_cast<int>(n(2)), n(3));
        if (c.name == "sendto") describe_guest_peer(r, m, p(4), static_cast<int>(n(5)));
        break;
    case Shape::WsaTransfer:
        r.detail = numbers("buffers=%u overlapped=%d routine=%d", n(2), a[5] != 0, a[6] != 0);
        break;
    case Shape::WsaTransferName:
        r.detail = numbers("buffers=%u overlapped=%d routine=%d", n(2), a[7] != 0, a[8] != 0);
        if (c.name == "WSASendTo") describe_guest_peer(r, m, p(5), static_cast<int>(n(6)));
        break;
    case Shape::WsaMessage:
        if (c.name == "WSASendMsg" && a[1] != 0) {  // WSAMSG: name, namelen
            const GuestAddr name = m.read_ptr(p(1)).value_or(0);
            const u32 length = m.read_u32(p(1) + (m.cpu_is_64bit() ? 8 : 4)).value_or(0);
            describe_guest_peer(r, m, name, static_cast<int>(length));
        }
        break;
    case Shape::Select: {
        const std::string timeout =
            a[4] == 0 ? std::string("forever")
                      : numbers("%d.%06ds", static_cast<int>(m.read_u32(p(4)).value_or(0)),
                                static_cast<int>(m.read_u32(p(4) + 4).value_or(0)));
        r.detail = "read=" + set_size(m, p(1)) + " write=" + set_size(m, p(2)) + " except=" + set_size(m, p(3)) +
                   " timeout=" + timeout;
        break;
    }
    case Shape::Poll:
        r.detail = numbers("sockets=%u timeout=%dms", n(1), static_cast<int>(n(2)));
        break;
    case Shape::WaitEvents:
        r.detail = numbers("events=%u all=%u timeout=%dms", n(0), n(2), static_cast<int>(n(3)));
        break;
    case Shape::EventSelect:
        r.every = true;
        r.detail = numbers("mask=0x%x", n(c.arg_count - 1));
        break;
    case Shape::Lookup:
    case Shape::LookupPointer:
        r.every = true;
        break;
    default:
        break;
    }
}

/// The result of a call that returns 0 or SOCKET_ERROR (or a byte count).
void describe_status(const Context& c, u32 value, NetRecord& r) {
    if (value != kSocketError) {
        if (returns_bytes(c.shape)) r.bytes = value;
        return;
    }
    r.error = c.mgr.last_error();
    r.outcome = r.error == WSA_IO_PENDING ? NetOutcome::Pending : NetOutcome::Fail;
}

/// What the call produced.
void describe_after(const Context& c, Marshaler& m, const std::array<u64, 10>& a, NetRecord& r) {
    const auto p = [&](usize i) { return static_cast<GuestAddr>(a[i]); };
    const u32 value = static_cast<u32>(m.return_value());
    const auto transferred = [&](GuestAddr count, GuestAddr overlapped) {
        if (r.outcome != NetOutcome::Ok) return;
        // lpNumberOfBytes* may be NULL with an OVERLAPPED: InternalHigh then.
        if (count != 0) {
            r.bytes = m.read_u32(count).value_or(0);
        } else if (overlapped != 0) {
            r.bytes = m.read_u32(overlapped + (m.cpu_is_64bit() ? 8 : 4)).value_or(0);
        }
    };

    switch (c.shape) {
    case Shape::Socket:
    case Shape::Accept:
        if (value == INVALID_SOCKET_VAL) {
            r.error = c.mgr.last_error();
            r.outcome = NetOutcome::Fail;
            break;
        }
        r.every = true;
        describe_socket(r, c.mgr, value);
        if (c.shape == Shape::Accept) {
            r.detail = numbers("listener=0x%x", static_cast<u32>(a[0]));
            sockaddr_storage peer{};
            socklen_t length = sizeof(peer);
            if (::getpeername(c.mgr.get_native_fd(value), reinterpret_cast<sockaddr*>(&peer), &length) == 0) {
                describe_peer(r, peer);
            }
        }
        break;
    case Shape::NameOut:
        describe_status(c, value, r);
        if (r.outcome == NetOutcome::Ok) {
            const auto name = guest_address(m, p(1), static_cast<int>(m.read_u32(p(2)).value_or(0)));
            if (name && c.name == "getpeername") describe_peer(r, *name);
            if (name && c.name == "getsockname") r.address_class = networking::address_class(*name);
        }
        break;
    case Shape::Option:
        describe_status(c, value, r);
        if (c.name == "getsockopt" && r.outcome == NetOutcome::Ok) {
            r.detail = option_value(m, static_cast<u32>(a[1]), static_cast<u32>(a[2]), p(3), m.read_u32(p(4)).value_or(0));
        }
        break;
    case Shape::TransferName:
        describe_status(c, value, r);
        if (c.name == "recvfrom" && a[4] != 0 && a[5] != 0 && (r.outcome == NetOutcome::Ok || r.error == WSAEMSGSIZE)) {
            describe_guest_peer(r, m, p(4), static_cast<int>(m.read_u32(p(5)).value_or(0)));
        }
        break;
    case Shape::WsaTransfer:
        describe_status(c, value, r);
        transferred(p(3), p(5));
        break;
    case Shape::WsaTransferName:
        describe_status(c, value, r);
        transferred(p(3), p(7));
        if (c.name == "WSARecvFrom" && a[5] != 0 && a[6] != 0 && r.outcome == NetOutcome::Ok) {
            describe_guest_peer(r, m, p(5), static_cast<int>(m.read_u32(p(6)).value_or(0)));
        }
        break;
    case Shape::WsaMessage:
        describe_status(c, value, r);
        if (c.name == "WSASendMsg") {
            transferred(p(3), p(4));
        } else {
            transferred(p(2), p(3));
            if (r.outcome == NetOutcome::Ok && a[1] != 0) {
                const GuestAddr name = m.read_ptr(p(1)).value_or(0);
                const u32 length = m.read_u32(p(1) + (m.cpu_is_64bit() ? 8 : 4)).value_or(0);
                describe_guest_peer(r, m, name, static_cast<int>(length));
            }
        }
        break;
    case Shape::Select:
    case Shape::Poll:
        describe_status(c, value, r);
        if (value == 0) r.outcome = NetOutcome::Timeout;
        if (r.outcome == NetOutcome::Ok) r.result = value;
        break;
    case Shape::WaitEvents:
        if (value == 0xFFFFFFFFu) {
            r.outcome = NetOutcome::Fail;
            r.error = c.mgr.last_error();
        } else if (value == kWaitTimeout) {
            r.outcome = NetOutcome::Timeout;
        } else {
            r.result = value;
        }
        break;
    case Shape::EnumEvents:
        describe_status(c, value, r);
        if (r.outcome == NetOutcome::Ok) {
            const u32 events = m.read_u32(p(2)).value_or(0);
            for (u32 bit = 0; bit < 10; ++bit) {
                if ((events & (1u << bit)) == 0 || r.error != 0) continue;
                r.error = m.read_u32(p(2) + 4 + bit * 4).value_or(0);
            }
            r.detail = numbers("events=0x%x", events);
            r.every = (events & kFdConnectAcceptClose) != 0;
        }
        break;
    case Shape::OverlappedResult:
        if (value == 0) {
            r.outcome = NetOutcome::Fail;
            r.error = c.mgr.last_error();
        } else {
            r.bytes = m.read_u32(p(2)).value_or(0);
        }
        break;
    case Shape::Lookup:
        r.error = value;
        if (value != 0) r.outcome = value == WSA_IO_PENDING ? NetOutcome::Pending : NetOutcome::Fail;
        break;
    case Shape::LookupPointer:
        if (m.return_value() == 0) {
            r.outcome = NetOutcome::Fail;
            r.error = c.mgr.last_error();
        }
        break;
    default:
        describe_status(c, value, r);
        break;
    }
}

void socket_call_recorded(void* context, HostCall inner, Marshaler& m) {
    const auto& c = *static_cast<const Context*>(context);
    std::array<u64, 10> a{};
    for (u32 i = 0; i < c.arg_count && i < a.size(); ++i) a[i] = m.arg(i);

    NetRecord record;
    std::string call = c.name;
    describe_before(c, m, a, record, call);
    if (const int index = overlapped_index(c); index >= 0 && a[static_cast<usize>(index)] != 0) {
        // Before the call: its completion can arrive before it returns.
        Issued& table = issued();
        std::lock_guard lock(table.mutex);
        if (table.calls.size() > 100000) table.calls.clear();
        table.calls[static_cast<GuestAddr>(a[static_cast<usize>(index)])] = c.name.c_str();
    }

    const NetStopwatch watch;
    inner(m);
    record.ms = watch.ms();

    describe_after(c, m, a, record);
    record.call = call.c_str();
    c.recorder.add(record);
}

}  // namespace

void record_socket_calls(DllExports& exports, Ws2Manager& mgr, NetRecorder& recorder) {
    for (ExportEntry& entry : exports.entries) {
        if (!entry.handler) continue;
        const auto* known = std::find_if(std::begin(kRecorded), std::end(kRecorded),
                                         [&](const Recorded& r) { return r.name == entry.name; });
        if (known == std::end(kRecorded)) continue;
        // Lives as long as the process: guest threads may be inside a call at exit.
        auto* context = new Context{recorder, mgr, entry.name, known->shape, entry.stdcall_bytes / 4u};
        entry.handler = wrap_handler(std::move(entry.handler), &socket_call_recorded, context);
    }
}

void note_recorded_peer(const sockaddr_storage& from) { t_completed_peer = from; }

void record_socket_completion(NetRecorder& recorder, const Ws2Manager& mgr, u32 guest_socket, GuestAddr overlapped,
                              u32 bytes, u32 error, bool completed_synchronously) {
    const auto peer = std::exchange(t_completed_peer, std::nullopt);
    if (completed_synchronously) return;  // the call itself reported it
    std::string call = "complete ";
    {
        Issued& table = issued();
        std::lock_guard lock(table.mutex);
        const auto it = table.calls.find(overlapped);
        call += it != table.calls.end() ? it->second : "request";
    }
    NetRecord record;
    record.call = call.c_str();
    describe_socket(record, mgr, guest_socket);
    if (peer) describe_peer(record, *peer);
    record.bytes = bytes;
    record.error = error;
    if (error != 0) record.outcome = NetOutcome::Fail;
    recorder.add(record);
}

}  // namespace vitreo::winapi::inline ws2_32
