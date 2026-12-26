// SPDX-License-Identifier: LGPL-2.1-only

/// @file ws2_32_registration.cpp
/// @brief Export table for ws2_32.
///
/// Composition only: maps export names and ordinals to the handlers in
/// ws2_32.cpp and records each one's stdcall byte count. Winsock is the DLL
/// where ordinals matter most -- the BSD socket calls are reached by ordinal 1
/// through 23 by design, and a guest that resolves them that way gets whatever
/// this table says ordinal 3 is.
///
/// Split out of ws2_32.cpp, which was 6,077 lines with a sixth of that being
/// this table.
///
/// The export inventory this produces is verified byte-for-byte by
/// tools/architecture/check_export_inventory.sh -- which for this file also
/// checks the ordinals, not just the names.
///
/// VITREO_LARGE_FILE_OK: declarative ABI table -- one entry per export, each
/// naming a handler and its stdcall byte count. Plan section 4.1 exempts these
/// because length here tracks how many Winsock exports Vitreo implements, not
/// how much logic one file carries.

#include <array>
#include <cstring>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "winapi/networking/ws2_32/ws2_32.hpp"
#include "winapi/networking/ws2_32/ws2_32_internal.hpp"
#include "winapi/networking/ws2_32/ws2_net_record.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "ipc/ipc_gate.hpp"

#include <vitreo/common.hpp>

#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <cerrno>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <atomic>

namespace vitreo::winapi::inline ws2_32 {

using namespace ws2;

namespace {

struct NamespaceLookup {
    u32 name_space{};
    bool yielded{};
};

struct NamespaceLookupTable {
    std::mutex mutex;
    u64 next_handle{0x4C530001u};
    std::unordered_map<u64, NamespaceLookup> lookups;
};

std::string active_host_network_name() {
    struct ifaddrs* interfaces = nullptr;
    if (::getifaddrs(&interfaces) != 0) return {};
    std::string result;
    for (const struct ifaddrs* current = interfaces;
         current != nullptr; current = current->ifa_next) {
        if (current->ifa_addr == nullptr || current->ifa_name == nullptr) continue;
        const unsigned flags = current->ifa_flags;
        if ((flags & IFF_UP) == 0 || (flags & IFF_LOOPBACK) != 0) continue;
        const int family = current->ifa_addr->sa_family;
        if (family != AF_INET && family != AF_INET6) continue;
        result = current->ifa_name;
        break;
    }
    ::freeifaddrs(interfaces);
    return result;
}

} // namespace

// =============================================================================
// Export Table Factory
// =============================================================================

namespace {

// WSA_E_NO_MORE, as WSALookupServiceNextW reports it.
constexpr u32 WSA_E_NO_MORE_LOCAL = 10110;

/// What the WSALookupService* exports share: the manager and one table of
/// open lookups. Owned by the entries (append_rows shared_ptr overload).
struct Ws2LookupCtx {
    Ws2Manager& mgr;
    std::shared_ptr<NamespaceLookupTable> namespace_lookups;
};

void ws2_32_WSADuplicateSocketW(Marshaler& m, Ws2Manager& mgr) {
    impl_WSADuplicateSocket(m, mgr, true);
}
void ws2_32_WSADuplicateSocketA(Marshaler& m, Ws2Manager& mgr) {
    impl_WSADuplicateSocket(m, mgr, false);
}

// int __WSAFDIsSet(SOCKET fd, fd_set* set)
// Returns non-zero if fd is in the fd_set, 0 otherwise
void ws2_32_WSAFDIsSet(Marshaler& m) {
    GuestAddr set_ptr = m.arg_ptr(1);
    if (!set_ptr) {
        m.set_return(0);
        return;
    }
    auto count_res = m.read_u32(set_ptr);
    if (count_res.is_err()) {
        m.set_return(0);
        return;
    }
    // FD_SETSIZE is a caller compile-time choice (Mono uses 1024).
    // Cap only to bound guest memory walks.
    u32 count = count_res.value();
    constexpr u32 kMaxFdSet = 65536u;
    if (count > kMaxFdSet) count = kMaxFdSet;
    const bool is64 = m.cpu_is_64bit();
    const u32 arr_off = is64 ? 8u : 4u;
    const u32 stride  = is64 ? 8u : 4u;
    const u64 sock = is64 ? m.arg(0) : (m.arg(0) & 0xFFFFFFFFull);
    for (u32 i = 0; i < count; ++i) {
        u64 entry = 0;
        if (is64) {
            auto r = m.read_u64(set_ptr + arr_off + i * stride);
            if (r.is_err()) continue;
            entry = r.value();
        } else {
            auto r = m.read_u32(set_ptr + arr_off + i * stride);
            if (r.is_err()) continue;
            entry = r.value();
        }
        if (entry == sock) {
            VITREO_TRACE("[ws2_32] __WSAFDIsSet(0x%llx) -> found\n",
                         static_cast<unsigned long long>(sock));
            m.set_return(1);
            return;
        }
    }
    VITREO_TRACE("[ws2_32] __WSAFDIsSet(0x%llx) -> not found\n",
                 static_cast<unsigned long long>(sock));
    m.set_return(0);
}

void ws2_32_WSACreateEvent(Marshaler& m, Ws2Manager& mgr) {
    // WSAEVENT WSACreateEvent(void)
    // Returns a manual-reset event, initially non-signaled
    SyncManager* sync = mgr.sync_manager();
    if (!sync) {
        mgr.set_last_error(WSASYSCALLFAILURE);
        m.set_return(0); // WSA_INVALID_EVENT = NULL
        return;
    }
    Handle h = sync->create_event(true, false, "");
    VITREO_TRACE("[ws2_32] WSACreateEvent -> handle=0x%x\n", h);
    if (wsa_event_diag_enabled()) {
        std::fprintf(stderr,
                     "[ws2-event] tid=%u create event=0x%x\n",
                     ThreadManager::get_current_thread_id_static(), h);
    }
    m.set_return(static_cast<u64>(h));
}

void ws2_32_WSACloseEvent(Marshaler& m, Ws2Manager& mgr) {
    if (m.arg(0) == 0) { mgr.set_last_error(6); m.set_return(0); return; }
    // BOOL WSACloseEvent(WSAEVENT hEvent)
    Handle h = static_cast<Handle>(m.arg(0));
    VITREO_TRACE("[ws2_32] WSACloseEvent(handle=0x%x)\n", h);
    // Clean up any socket event associations referencing this event
    mgr.remove_event_assoc_by_event(static_cast<u32>(h));
    // Close the event in SyncManager if available. An unknown or
    // already-closed handle fails WSA_INVALID_HANDLE (6)
    // (ws2_misc_probe close_bogus / close_twice).
    SyncManager* sync = mgr.sync_manager();
    if (sync == nullptr || !sync->close_handle(h)) {
        mgr.set_last_error(6);
        m.set_return(0);
        return;
    }
    m.set_return(1); // TRUE
}

void ws2_32_WSAEventSelect(Marshaler& m, Ws2Manager& mgr) {
    // int WSAEventSelect(SOCKET s, WSAEVENT hEventObject, long lNetworkEvents)
    u32 guest_socket = static_cast<u32>(m.arg(0));
    Handle event_handle = static_cast<Handle>(m.arg(1));
    u32 network_events = static_cast<u32>(m.arg(2));
    VITREO_TRACE("[ws2_32] WSAEventSelect(socket=0x%x, event=0x%x, events=0x%x)\n",
                 guest_socket, event_handle, network_events);
    ipc::ipc_log(
        "WSAEventSelect socket=0x%x event=0x%x mask=0x%x",
        guest_socket, event_handle, network_events);

    int native_fd = mgr.get_native_fd(guest_socket);
    if (native_fd < 0) {
        mgr.set_last_error(WSAENOTSOCK);
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
        return;
    }
    // Learn WSAEventSelect: lNetworkEvents 0 cancels the association
    // and ignores hEventObject; a NULL event with events selected is
    // WSAEINVAL (ws2_event_record_probe select_null_event).
    if (network_events == 0) {
        mgr.cancel_network_events(guest_socket);
        m.set_return(0);
        return;
    }
    if (event_handle == 0) {
        mgr.set_last_error(WSAEINVAL);
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
        return;
    }
    // WSAEventSelect makes the socket nonblocking.
    int flags_val = ::fcntl(native_fd, F_GETFL, 0);
    if (flags_val >= 0) {
        ::fcntl(native_fd, F_SETFL, flags_val | O_NONBLOCK);
    }
    if (wsa_event_diag_enabled()) {
        std::fprintf(
            stderr,
            "[ws2-event] tid=%u associate socket=0x%x event=0x%x "
            "mask=0x%x\n",
            ThreadManager::get_current_thread_id_static(), guest_socket,
            event_handle, network_events);
    }
    // Replaces any previous association, clears the record, and
    // records what already holds.
    mgr.select_network_events(guest_socket,
                              static_cast<u32>(event_handle),
                              network_events);

    m.set_return(0); // Success
}

// int WSAAsyncSelect(SOCKET s, HWND hWnd, u_int wMsg, long lEvent) -- 16.
// Learn: requests Windows message notification of the lEvent network events,
// cancelling any earlier WSAAsyncSelect or WSAEventSelect; the socket becomes
// nonblocking; lEvent 0 cancels. Measured on Windows 11
// (tools/oracle_probe/wsa_async_select_probe.c, x86 and x64):
//  - before WSAStartup -> WSANOTINITIALISED; an invalid socket ->
//    WSAENOTSOCK; a NULL or non-window hWnd -> WSAEINVAL, even with lEvent 0;
//    an lEvent bit above FD_ADDRESS_LIST_CHANGE (0x3FF) -> WSAEINVAL; wMsg 0
//    is accepted.
//  - ioctlsocket(FIONBIO, 0) fails WSAEINVAL until lEvent 0 clears it.
//  - the posting rules are the WSAEventSelect provider's occurrences
//    (refresh_socket_events.cpp) delivered as messages; see
//    tests/oracle_data/wsa_async_select_probe{32,64}.expected.
void ws2_32_WSAAsyncSelect(Marshaler& m, Ws2Manager& mgr) {
    const u32 guest_socket = static_cast<u32>(m.arg(0));
    const u64 hwnd = m.arg(1);
    const u32 message = m.arg32(2);
    const u32 events = m.arg32(3);
    constexpr u32 kAllEvents = 0x3FF;  // FD_READ .. FD_ADDRESS_LIST_CHANGE
    if (!mgr.winsock_ready()) {
        mgr.set_last_error(WSANOTINITIALISED);
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
        return;
    }
    const int native_fd = mgr.get_native_fd(guest_socket);
    if (guest_socket == 0 || native_fd < 0) {
        mgr.set_last_error(WSAENOTSOCK);
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
        return;
    }
    if (hwnd == 0 || !mgr.window_exists(hwnd) || (events & ~kAllEvents) != 0) {
        mgr.set_last_error(WSAEINVAL);
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
        return;
    }
    const int flags_val = ::fcntl(native_fd, F_GETFL, 0);
    if (flags_val >= 0) (void)::fcntl(native_fd, F_SETFL, flags_val | O_NONBLOCK);
    if (events == 0) {
        mgr.cancel_network_events(guest_socket);
    } else {
        mgr.async_select_network_events(guest_socket, hwnd, message, events);
    }
    mgr.set_last_error(0);
    m.set_return(0);
}

void ws2_32_WSAEnumNetworkEvents(Marshaler& m, Ws2Manager& mgr) {
    // int WSAEnumNetworkEvents(SOCKET s, WSAEVENT hEventObject,
    //                         LPWSANETWORKEVENTS lpNetworkEvents)
    u32 guest_socket = static_cast<u32>(m.arg(0));
    Handle event_handle = static_cast<Handle>(m.arg(1));
    GuestAddr events_ptr = m.arg_ptr(2);
    VITREO_TRACE("[ws2_32] WSAEnumNetworkEvents(socket=0x%x, event=0x%x)\n",
                 guest_socket, event_handle);
    // Win32 validates the socket handle before anything else; an
    // INVALID_SOCKET (0) yields SOCKET_ERROR + WSAENOTSOCK.
    if (guest_socket == 0 || mgr.get_native_fd(guest_socket) < 0) {
        mgr.set_last_error(WSAENOTSOCK);  // ws2_misc_probe enum_bad_socket
        m.set_return(0xFFFFFFFFu);
        return;
    }
    // A NULL lpNetworkEvents fails WSAEINVAL before anything is
    // cleared or reset (ws2_misc_probe enum_null_out: event_still_set=1),
    // and an hEventObject that is not an event fails WSAENOTSOCK
    // (enum_bad_event).
    if (events_ptr == 0) {
        mgr.set_last_error(WSAEINVAL);
        m.set_return(0xFFFFFFFFu);
        return;
    }
    // An hEventObject that is not an event fails WSAENOTSOCK before
    // the record is touched (ws2_misc_probe enum_bad_event).
    if (event_handle != 0 && mgr.sync_manager() != nullptr &&
        !mgr.sync_manager()->reset_event(event_handle)) {
        mgr.set_last_error(WSAENOTSOCK);
        m.set_return(0xFFFFFFFFu);
        return;
    }

    // Learn WSAEnumNetworkEvents: the record is returned and cleared,
    // and hEventObject (when not NULL) reset, as one step; NULL leaves
    // the associated event signaled (ws2_event_record_probe
    // reset_after_enum_null). Only lNetworkEvents and the iErrorCode
    // slots of reported events are written; the others keep what the
    // caller had (ws2_misc_probe enum_ok: err0=0xcccccccc).
    u32 reported_events = 0;
    std::array<u32, 10> errors{};
    mgr.take_network_events(guest_socket, event_handle,
                            &reported_events, &errors);
    (void)m.write_u32(events_ptr, reported_events);
    for (u32 bit = 0; bit < 10; ++bit) {
        if ((reported_events & (1u << bit)) == 0) continue;
        (void)m.write_u32(events_ptr + 4 + bit * 4, errors[bit]);
    }
    if (reported_events != 0) {
        ipc::ipc_log(
            "WSAEnumNetworkEvents socket=0x%x event=0x%x -> "
            "events=0x%x",
            guest_socket, event_handle, reported_events);
    }
    VITREO_TRACE("[ws2_32] WSAEnumNetworkEvents -> events=0x%x\n", reported_events);

    m.set_return(0); // Success
}

// InetNtopW: the wide form of inet_ntop. Learn (InetNtopW): identical
// conversion, but the destination is wide characters and the length is a
// character count, not a byte count. Formats through the narrow path and
// widens -- every character an address can produce is ASCII.
void ws2_32_InetNtopW(Marshaler& m, Ws2Manager& mgr) {
    const u32 family = static_cast<u32>(m.arg(0));
    const GuestAddr addr_ptr = m.arg_ptr(1);
    const GuestAddr dst = m.arg_ptr(2);
    const usize dst_chars = static_cast<usize>(m.arg(3));
    constexpr u32 kAfInet = 2;
    constexpr u32 kAfInet6 = 23;  // Windows value
    if (addr_ptr == 0 || dst == 0 || dst_chars == 0 ||
        (family != kAfInet && family != kAfInet6)) {
        mgr.set_last_error(WSAEFAULT);
        m.set_return(0);
        return;
    }
    char text[INET6_ADDRSTRLEN] = {};
    if (family == kAfInet) {
        u32 raw = 0;
        if (m.memory().read_bytes(
                addr_ptr, reinterpret_cast<Byte*>(&raw),
                sizeof(raw)).is_err()) {
            mgr.set_last_error(WSAEFAULT);
            m.set_return(0);
            return;
        }
        struct in_addr a {};
        a.s_addr = raw;
        if (::inet_ntop(AF_INET, &a, text, sizeof(text)) == nullptr) {
            mgr.set_last_error(WSAEFAULT);
            m.set_return(0);
            return;
        }
    } else {
        std::array<u8, 16> raw{};
        if (m.memory().read_bytes(
                addr_ptr, reinterpret_cast<Byte*>(raw.data()),
                raw.size()).is_err()) {
            mgr.set_last_error(WSAEFAULT);
            m.set_return(0);
            return;
        }
        struct in6_addr a {};
        std::memcpy(&a, raw.data(), raw.size());
        if (::inet_ntop(AF_INET6, &a, text, sizeof(text)) == nullptr) {
            mgr.set_last_error(WSAEFAULT);
            m.set_return(0);
            return;
        }
    }
    const usize len = std::strlen(text);
    if (len + 1 > dst_chars) {
        mgr.set_last_error(WSAEINVAL);
        m.set_return(0);
        return;
    }
    for (usize i = 0; i <= len; ++i) {
        (void)m.write_u16(dst + static_cast<GuestAddr>(i * 2),
                          static_cast<u16>(text[i]));
    }
    m.set_return(static_cast<u64>(dst));
}

void ws2_32_WSAEnumNameSpaceProvidersW(Marshaler& m) {
    GuestAddr len_ptr = m.arg_ptr(0);
    (void)m.arg_ptr(1);
    if (len_ptr) (void)m.write_u32(len_ptr, 0);
    m.set_return(0);
}

void ws2_32_WSALookupServiceBeginW(Marshaler& m, Ws2LookupCtx& c) {
    const GuestAddr restrictions = m.arg_ptr(0);
    (void)m.arg(1);
    GuestAddr lookup = m.arg_ptr(2);
    if (restrictions == 0 || lookup == 0) {
        c.mgr.set_last_error(WSAEFAULT);
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
        return;
    }
    const u32 namespace_offset = m.cpu_is_64bit() ? 40u : 20u;
    const auto name_space = m.read_u32(restrictions + namespace_offset);
    if (name_space.is_err()) {
        c.mgr.set_last_error(WSAEFAULT);
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
        return;
    }
    u64 handle = 0;
    {
        std::lock_guard lock(c.namespace_lookups->mutex);
        handle = c.namespace_lookups->next_handle++;
        c.namespace_lookups->lookups.emplace(
            handle, NamespaceLookup{name_space.value(), false});
    }
    if (m.write_ptr(lookup, handle).is_err()) {
        std::lock_guard lock(c.namespace_lookups->mutex);
        c.namespace_lookups->lookups.erase(handle);
        c.mgr.set_last_error(WSAEFAULT);
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
        return;
    }
    ipc::ipc_log(
        "WSALookupServiceBeginW namespace=%u -> 0x%llx",
        name_space.value(), static_cast<unsigned long long>(handle));
    m.set_return(0);
}

void ws2_32_WSALookupServiceNextW(Marshaler& m, Ws2LookupCtx& c) {
    const u64 handle = m.arg(0);
    (void)m.arg(1);
    const GuestAddr length_ptr = m.arg_ptr(2);
    const GuestAddr results = m.arg_ptr(3);
    constexpr u32 NS_NLA = 15;

    std::lock_guard lock(c.namespace_lookups->mutex);
    const auto found = c.namespace_lookups->lookups.find(handle);
    if (found == c.namespace_lookups->lookups.end()) {
        c.mgr.set_last_error(6u); // WSA_INVALID_HANDLE
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
        return;
    }
    const std::string interface_name = active_host_network_name();
    if (found->second.name_space != NS_NLA || found->second.yielded ||
        interface_name.empty()) {
        c.mgr.set_last_error(WSA_E_NO_MORE_LOCAL);
        ipc::ipc_log(
            "WSALookupServiceNextW handle=0x%llx namespace=%u "
            "interface='%s' -> WSA_E_NO_MORE",
            static_cast<unsigned long long>(handle),
            found->second.name_space, interface_name.c_str());
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
        return;
    }
    if (length_ptr == 0 || results == 0) {
        c.mgr.set_last_error(WSAEFAULT);
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
        return;
    }

    const bool is64 = m.cpu_is_64bit();
    const u32 query_size = is64 ? 120u : 60u;
    const u32 namespace_offset = is64 ? 40u : 20u;
    const u32 name_pointer_offset = is64 ? 8u : 4u;
    const u32 name_bytes = static_cast<u32>(
        (interface_name.size() + 1u) * sizeof(char16_t));
    const u32 required = query_size + name_bytes;
    const auto capacity = m.read_u32(length_ptr);
    if (capacity.is_err()) {
        c.mgr.set_last_error(WSAEFAULT);
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
        return;
    }
    if (capacity.value() < required) {
        (void)m.write_u32(length_ptr, required);
        c.mgr.set_last_error(WSAEFAULT);
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
        return;
    }

    std::vector<Byte> zeroes(required, 0);
    if (m.memory().write_bytes(results, zeroes.data(), zeroes.size()).is_err() ||
        m.write_u32(results, query_size).is_err() ||
        m.write_ptr(results + name_pointer_offset,
                    results + query_size).is_err() ||
        m.write_u32(results + namespace_offset, NS_NLA).is_err()) {
        c.mgr.set_last_error(WSAEFAULT);
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
        return;
    }
    for (u32 i = 0; i < interface_name.size(); ++i) {
        if (m.write_u16(results + query_size + i * 2u,
                        static_cast<u16>(
                            static_cast<unsigned char>(interface_name[i])))
                .is_err()) {
            c.mgr.set_last_error(WSAEFAULT);
            m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
            return;
        }
    }
    if (m.write_u16(results + query_size +
                        static_cast<u32>(interface_name.size()) * 2u,
                    0)
            .is_err() ||
        m.write_u32(length_ptr, required).is_err()) {
        c.mgr.set_last_error(WSAEFAULT);
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
        return;
    }
    found->second.yielded = true;
    VITREO_TRACE(
        "[ws2_32] WSALookupServiceNextW(handle=0x%llx) -> "
        "network '%s'\n",
        static_cast<unsigned long long>(handle), interface_name.c_str());
    m.set_return(0);
}

void ws2_32_WSALookupServiceEnd(Marshaler& m, Ws2LookupCtx& c) {
    const u64 handle = m.arg(0);
    std::lock_guard lock(c.namespace_lookups->mutex);
    if (c.namespace_lookups->lookups.erase(handle) == 0) {
        c.mgr.set_last_error(6u); // WSA_INVALID_HANDLE
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
        return;
    }
    m.set_return(0);
}

void ws2_32_WSAResetEvent(Marshaler& m, Ws2Manager& mgr) {
    u32 evt = static_cast<u32>(m.arg(0));
    SyncManager* sync = mgr.sync_manager();
    if (sync && sync->reset_event(static_cast<Handle>(evt))) {
        if (wsa_event_diag_enabled()) {
            std::fprintf(stderr,
                         "[ws2-event] tid=%u reset event=0x%x\n",
                         ThreadManager::get_current_thread_id_static(),
                         evt);
        }
        m.set_return(1);
    } else {
        mgr.set_last_error(6);  // WSA_INVALID_HANDLE (ws2_misc_probe reset_bogus)
        m.set_return(0);
    }
}

void ws2_32_WSASetEvent(Marshaler& m, Ws2Manager& mgr) {
    u32 evt = static_cast<u32>(m.arg(0));
    SyncManager* sync = mgr.sync_manager();
    if (sync && sync->set_event(static_cast<Handle>(evt))) {
        if (wsa_event_diag_enabled()) {
            std::fprintf(stderr,
                         "[ws2-event] tid=%u set event=0x%x\n",
                         ThreadManager::get_current_thread_id_static(),
                         evt);
        }
        m.set_return(1);
    } else {
        mgr.set_last_error(6);  // WSA_INVALID_HANDLE (ws2_misc_probe set_bogus)
        m.set_return(0);
    }
}

void ws2_32_WSASetServiceW(Marshaler& m, Ws2Manager& mgr) {
    // INT WSASetServiceW(LPWSAQUERYSETW, WSAESETSERVICEOP, DWORD).
    // Vitreo has no namespace provider to register a service with;
    // returning success here reported a registration that never
    // happened. Fail with a documented WSASetService error instead.
    (void)m.arg_ptr(0); (void)m.arg(1); (void)m.arg(2);
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ws2_32!WSASetServiceW: "
                             "no namespace provider accepts registrations\n");
    }
    mgr.set_last_error(WSAEINVAL);
    m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
}

void ws2_32_WSAWaitForMultipleEvents(Marshaler& m, Ws2Manager& mgr) {
    const u32 count = static_cast<u32>(m.arg(0));
    const GuestAddr handles_ptr = m.arg_ptr(1);
    const bool wait_all = m.arg32(2) != 0;
    u32 timeout = static_cast<u32>(m.arg(3));
    // BOOL on x64 stack slot (index 4): use arg32.
    const bool alertable = m.arg32(4) != 0;

    if (count == 0 || count > 64 || handles_ptr == 0) {
        mgr.set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(WAIT_FAILED);
        return;
    }

    const u32 handle_stride = m.cpu_is_64bit() ? 8u : 4u;
    std::vector<Handle> handles(count);
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr address =
            handles_ptr + static_cast<GuestAddr>(i) * handle_stride;
        const auto value =
            m.cpu_is_64bit()
                ? m.memory().read_u64(address)
                : m.memory().read_u32(address).map(
                      [](u32 handle) {
                          return static_cast<u64>(handle);
                      });
        if (!value.is_ok()) {
            mgr.set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(WAIT_FAILED);
            return;
        }
        handles[i] = static_cast<Handle>(value.value());
    }

    bool log_this_wait = false;
    if (wsa_event_diag_enabled()) {
        static std::atomic<u32> wait_log_count{0};
        const u32 log_index =
            wait_log_count.fetch_add(1, std::memory_order_relaxed);
        if (log_index < 64) {
            log_this_wait = true;
            std::fprintf(
                stderr,
                "[ws2-event] tid=%u wait-enter count=%u wait_all=%u "
                "timeout=%u alertable=%u handles=",
                ThreadManager::get_current_thread_id_static(), count,
                wait_all ? 1u : 0u, timeout, alertable ? 1u : 0u);
            for (Handle handle : handles) {
                std::fprintf(stderr, " 0x%x", handle);
            }
            std::fprintf(stderr, "\n");
        }
    }
    const u32 result = mgr.wait_for_multiple_events(
        handles, wait_all, timeout, alertable);
    if (log_this_wait) {
        std::fprintf(
            stderr, "[ws2-event] tid=%u wait-exit result=0x%x\n",
            ThreadManager::get_current_thread_id_static(), result);
    }
    VITREO_TRACE(
        "[ws2_32] WSAWaitForMultipleEvents(count=%u wait_all=%u "
        "timeout=%u alertable=%u) -> 0x%x\n",
        count, wait_all ? 1u : 0u, timeout, alertable ? 1u : 0u,
        result);
    m.set_return(result);
}

void ws2_32_WSCEnumProtocols(Marshaler& m) {
    (void)m.arg_ptr(0); (void)m.arg_ptr(1);
    GuestAddr buflen = m.arg_ptr(2);
    GuestAddr err_p = m.arg_ptr(3);
    if (buflen) (void)m.write_u32(buflen, 0);
    if (err_p) (void)m.write_u32(err_p, 0);
    m.set_return(0);
}

// int WSCGetProviderInfo(LPGUID lpProviderId, WSC_PROVIDER_INFO_TYPE
//     InfoType, PBYTE Info, size_t* InfoSize, DWORD Flags, LPINT lpErrno)
// Measured on Windows 11 (wine_staples_payload_probe "-- ws2_32"):
// SOCKET_ERROR always; a NULL lpProviderId or InfoSize -> WSAEFAULT; a GUID
// that is not an installed provider -> WSANO_RECOVERY. The catalog here has
// no installed WSC providers (WSCEnumProtocols reports none), so every GUID
// is unknown.
void ws2_32_WSCGetProviderInfo(Marshaler& m) {
    const GuestAddr guid = m.arg_ptr(0);
    (void)m.arg32(1);
    (void)m.arg_ptr(2);
    const GuestAddr size = m.arg_ptr(3);
    (void)m.arg32(4);
    const GuestAddr err_p = m.arg_ptr(5);
    constexpr u32 kWsaNoRecovery = 11003;
    const u32 err = (guid == 0 || size == 0) ? WSAEFAULT : kWsaNoRecovery;
    if (err_p) (void)m.write_u32(err_p, err);
    m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
}

void ws2_32_WSCGetProviderPath(Marshaler& m) {
    (void)m.arg_ptr(0); (void)m.arg_ptr(1); (void)m.arg_ptr(2);
    GuestAddr err_p = m.arg_ptr(3);
    if (err_p) (void)m.write_u32(err_p, WSAEINVAL);
    m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
}

// ---- Standard BSD socket ordinals (matching real Windows ws2_32.dll) ----
// Rows are in registration order (thunk addresses follow it), which is not
// ordinal order: select (18) precedes recvfrom (17).
constexpr ExportRow<Ws2Manager> kBsdSocketExports[] = {
    row<Ws2Manager, impl_accept>("accept", 1, 12),
    row<Ws2Manager, impl_bind>("bind", 2, 12),
    row<Ws2Manager, impl_closesocket>("closesocket", 3, 4),
    row<Ws2Manager, impl_connect>("connect", 4, 12),
    row<Ws2Manager, impl_getpeername>("getpeername", 5, 12),
    row<Ws2Manager, impl_getsockname>("getsockname", 6, 12),
    row<Ws2Manager, impl_getsockopt>("getsockopt", 7, 20),
    row<Ws2Manager, impl_htonl>("htonl", 8, 4),
    row<Ws2Manager, impl_htons>("htons", 9, 4),
    row<Ws2Manager, impl_ioctlsocket>("ioctlsocket", 10, 12),
    row<Ws2Manager, impl_inet_addr>("inet_addr", 11, 4),
    row<Ws2Manager, impl_inet_ntoa>("inet_ntoa", 12, 4),
    row<Ws2Manager, impl_listen>("listen", 13, 8),
    row<Ws2Manager, impl_ntohl>("ntohl", 14, 4),
    row<Ws2Manager, impl_ntohs>("ntohs", 15, 4),
    row<Ws2Manager, impl_recv>("recv", 16, 16),
    row<Ws2Manager, impl_select>("select", 18, 20),
    row<Ws2Manager, impl_recvfrom>("recvfrom", 17, 24),
    row<Ws2Manager, impl_send>("send", 19, 16),
    row<Ws2Manager, impl_sendto>("sendto", 20, 24),
    row<Ws2Manager, impl_setsockopt>("setsockopt", 21, 20),
    row<Ws2Manager, impl_shutdown>("shutdown", 22, 8),
    row<Ws2Manager, impl_socket>("socket", 23, 12),
};

// ---- Higher ordinals and named exports, in registration order ----
constexpr ExportRow<Ws2Manager> kWs2Exports[] = {
    // Higher ordinals (gethostby*, getprotoby*, etc.)
    row<Ws2Manager, impl_gethostbyname>("gethostbyname", 52, 4),
    row<Ws2Manager, impl_getprotobyname>("getprotobyname", 53, 4),
    row<Ws2Manager, impl_getprotobynumber>("getprotobynumber", 54, 4),
    row<Ws2Manager, impl_getservbyport>("getservbyport", 56, 8),
    row<Ws2Manager, impl_gethostname>("gethostname", 57, 8),

    // Winsock2 higher ordinals
    row<Ws2Manager, impl_WSAGetLastError>("WSAGetLastError", 111, 0),
    row<Ws2Manager, impl_WSASetLastError>("WSASetLastError", 112, 4),
    row<Ws2Manager, impl_WSAStartup>("WSAStartup", 115, 8),
    row<Ws2Manager, impl_WSACleanup>("WSACleanup", 116, 0),

    // dumpbin ws2_32: WSAAsyncGetHostByName @103 stdcall 20; Cancel @108 @4.
    // Imported by name.
    row<Ws2Manager, impl_WSAAsyncGetHostByName>("WSAAsyncGetHostByName", 103, 20),
    row<Ws2Manager, impl_WSACancelAsyncRequest>("WSACancelAsyncRequest", 108, 4),

    // Imported by name.
    row<Ws2Manager, impl_WSANtohs>("WSANtohs", 0, 12),
    row<Ws2Manager, impl_WSAHtons>("WSAHtons", 0, 12),
    row<Ws2Manager, impl_WSANtohl>("WSANtohl", 0, 12),
    row<Ws2Manager, impl_WSAHtonl>("WSAHtonl", 0, 12),
    row<Ws2Manager, impl_WSAAccept>("WSAAccept", 0, 20),
    row<Ws2Manager, impl_WSAPoll>("WSAPoll", 0, 12),

    row<Ws2Manager, ws2_32_WSAFDIsSet>("__WSAFDIsSet", 151, 8),

    // Named exports
    row<Ws2Manager, impl_GetHostNameW>("GetHostNameW", 0, 8),
    row<Ws2Manager, impl_WSAIoctl>("WSAIoctl", 0, 36),
    row<Ws2Manager, impl_WSARecv>("WSARecv", 0, 28),
    row<Ws2Manager, impl_WSARecvFrom>("WSARecvFrom", 0, 36),
    // WSARecvMsg is a provider extension discovered through
    // WSAIoctl(SIO_GET_EXTENSION_FUNCTION_POINTER).
    row<Ws2Manager, impl_WSARecvMsg>("WSARecvMsg", 0, 20),
    row<Ws2Manager, impl_WSASend>("WSASend", 0, 28),
    // dumpbin: WSASendDisconnect @93 stdcall 8 (imported by name).
    row<Ws2Manager, impl_WSASendDisconnect>("WSASendDisconnect", 93, 8),
    row<Ws2Manager, impl_WSASendTo>("WSASendTo", 0, 36),
    // INT WSASendMsg(SOCKET, LPWSAMSG, DWORD, LPDWORD, LPWSAOVERLAPPED,
    //                LPWSAOVERLAPPED_COMPLETION_ROUTINE)
    // https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsasendmsg
    row<Ws2Manager, impl_WSASendMsg>("WSASendMsg", 0, 24),
    row<Ws2Manager, impl_WSASocketA>("WSASocketA", 0, 24),
    row<Ws2Manager, impl_freeaddrinfo>("freeaddrinfo", 0, 4),
    row<Ws2Manager, impl_getaddrinfo>("getaddrinfo", 0, 16),
    row<Ws2Manager, impl_GetAddrInfoW>("GetAddrInfoW", 0, 16),
    row<Ws2Manager, impl_FreeAddrInfoW>("FreeAddrInfoW", 0, 4),
    // GetAddrInfoExW (10 args). DNS uses the ExW path. A missing export
    // fail-thunked to 0xFFFFFFFF blocks HTTPS name resolution.
    row<Ws2Manager, impl_GetAddrInfoExW>("GetAddrInfoExW", 0, 40),
    row<Ws2Manager, impl_FreeAddrInfoExW>("FreeAddrInfoExW", 0, 4),
    row<Ws2Manager, impl_FreeAddrInfoExW>("FreeAddrInfoEx", 0, 4),
    row<Ws2Manager, impl_GetAddrInfoExA>("GetAddrInfoExA", 0, 40),
    row<Ws2Manager, impl_GetAddrInfoExCancel>("GetAddrInfoExCancel", 0, 4),
    row<Ws2Manager, impl_GetAddrInfoExOverlappedResult>("GetAddrInfoExOverlappedResult", 0, 4),
    // Extension functions (mswsock, retrieved via WSAIoctl)
    row<Ws2Manager, impl_ConnectEx>("ConnectEx", 0, 28),
    row<Ws2Manager, impl_DisconnectEx>("DisconnectEx", 0, 16),
    row<Ws2Manager, impl_TransmitFile>("TransmitFile", 0, 28),
    row<Ws2Manager, impl_TransmitPackets>("TransmitPackets", 0, 24),
    row<Ws2Manager, ws2_32_WSACreateEvent>("WSACreateEvent", 0, 0),
    row<Ws2Manager, ws2_32_WSACloseEvent>("WSACloseEvent", 0, 4),
    row<Ws2Manager, ws2_32_WSAEventSelect>("WSAEventSelect", 0, 12),
    row<Ws2Manager, ws2_32_WSAEnumNetworkEvents>("WSAEnumNetworkEvents", 0, 12),
    row<Ws2Manager, impl_gethostbyaddr>("gethostbyaddr", 51, 12),
    row<Ws2Manager, impl_getservbyname>("getservbyname", 55, 8),
    // NOTE: inet_ntop was previously registered at ordinal 12 which collided
    // with inet_ntoa. Real ws2_32.dll exports inet_ntop at ordinal 507.
    row<Ws2Manager, impl_inet_ntop>("inet_ntop", 507, 16),
    row<Ws2Manager, ws2_32_InetNtopW>("InetNtopW", 0, 16),
    // NOTE: inet_pton was previously registered at ordinal 13 which collided
    // with listen. Real ws2_32.dll exports inet_pton at ordinal 508.
    row<Ws2Manager, impl_inet_pton>("inet_pton", 508, 12),
    row<Ws2Manager, impl_InetPtonW>("InetPtonW", 0, 12),
    row<Ws2Manager, impl_WSAAddressToStringA>("WSAAddressToStringA", 0, 20),
    row<Ws2Manager, impl_WSAStringToAddressA>("WSAStringToAddressA", 0, 20),
    row<Ws2Manager, impl_WSAAddressToStringW>("WSAAddressToStringW", 0, 20),
    row<Ws2Manager, impl_WSAStringToAddressW>("WSAStringToAddressW", 0, 20),
    // WSAEnumProtocolsA/W -- Windows ordinals 101/102
    row<Ws2Manager, impl_WSAEnumProtocolsA>("WSAEnumProtocolsA", 101, 12),
    row<Ws2Manager, impl_WSAEnumProtocolsW>("WSAEnumProtocolsW", 102, 12),
    row<Ws2Manager, impl_WSAConnect>("WSAConnect", 0, 28),
    // AcceptEx and GetAcceptExSockaddrs: extension functions retrieved via WSAIoctl
    row<Ws2Manager, ws2_AcceptEx>("AcceptEx", 0, 32),
    row<Ws2Manager, ws2_GetAcceptExSockaddrs>("GetAcceptExSockaddrs", 0, 32),
    // getnameinfo / GetNameInfoW(sa, salen, host, hostlen, serv, servlen, flags)
    row<Ws2Manager, impl_getnameinfo>("getnameinfo", 0, 28),
    row<Ws2Manager, impl_GetNameInfoW>("GetNameInfoW", 0, 28),

    // Wave 4: additional WS2_32 stub APIs
    // WSADuplicateSocket{A,W}(s, dwProcessId, lpProtocolInfo)
    row<Ws2Manager, ws2_32_WSADuplicateSocketW>("WSADuplicateSocketW", 0, 12),
    row<Ws2Manager, ws2_32_WSADuplicateSocketA>("WSADuplicateSocketA", 0, 12),
    row<Ws2Manager, ws2_32_WSAEnumNameSpaceProvidersW>("WSAEnumNameSpaceProvidersW", 0, 8),
    row<Ws2Manager, impl_WSAGetOverlappedResult>("WSAGetOverlappedResult", 0, 20),
};

constexpr ExportRow<Ws2LookupCtx> kWs2LookupExports[] = {
    row<Ws2LookupCtx, ws2_32_WSALookupServiceBeginW>("WSALookupServiceBeginW", 0, 12),
    row<Ws2LookupCtx, ws2_32_WSALookupServiceNextW>("WSALookupServiceNextW", 0, 16),
    row<Ws2LookupCtx, ws2_32_WSALookupServiceEnd>("WSALookupServiceEnd", 0, 4),
};

constexpr ExportRow<Ws2Manager> kWs2EventExports[] = {
    row<Ws2Manager, ws2_32_WSAResetEvent>("WSAResetEvent", 0, 4),
    row<Ws2Manager, ws2_32_WSASetEvent>("WSASetEvent", 0, 4),
    row<Ws2Manager, ws2_32_WSASetServiceW>("WSASetServiceW", 0, 12),
    row<Ws2Manager, impl_WSASocketW>("WSASocketW", 0, 24),
    row<Ws2Manager, ws2_32_WSAWaitForMultipleEvents>("WSAWaitForMultipleEvents", 0, 20),
    row<Ws2Manager, ws2_32_WSCEnumProtocols>("WSCEnumProtocols", 0, 16),
    row<Ws2Manager, ws2_32_WSCGetProviderPath>("WSCGetProviderPath", 0, 16),
    row<Ws2Manager, ws2_32_WSAAsyncSelect>("WSAAsyncSelect", 101, 16),
    row<Ws2Manager, ws2_32_WSCGetProviderInfo>("WSCGetProviderInfo", 0, 24),
};

}  // namespace

DllExports create_ws2_thunks(Ws2Manager& mgr) {
    DllExports exports;
    exports.entries.reserve(60);
    const auto lookup_ctx = std::make_shared<Ws2LookupCtx>(
        Ws2LookupCtx{mgr, std::make_shared<NamespaceLookupTable>()});

    // The standard BSD socket exports, ordinals 1-23 (kBsdSocketExports).
    append_rows(exports, kBsdSocketExports, mgr);
    // Higher ordinals and the named exports, up to WSAGetOverlappedResult.
    append_rows(exports, kWs2Exports, mgr);
    // WSALookupService{BeginW,NextW,End} share one lookup table.
    append_rows(exports, kWs2LookupExports, lookup_ctx);
    append_rows(exports, kWs2EventExports, mgr);

    if (auto* recorder = networking::start_net_recorder()) record_socket_calls(exports, mgr, *recorder);
    return exports;
}

// =============================================================================
// wsock32.dll Export Table Factory (Winsock 1.1)
// =============================================================================
//
// wsock32.dll and ws2_32.dll expose the same BSD-socket functions but under
// different ordinal numbering. The BSD block 1..9 and 13..23 coincide, but the
// three functions inet_addr / inet_ntoa / ioctlsocket are ordinals 10/11/12 in
// wsock32 and 11/12/10 in ws2_32. An import of wsock32 purely by ordinal
// gets the wrong function -- and a stdcall arg-count mismatch that corrupts
// the stack -- if it is served the ws2_32 table. This factory registers the
// correct wsock32 ordinals against the same shared Ws2Manager.

namespace {

// wsock32's __WSAFDIsSet: the same walk as ws2_32_WSAFDIsSet, without the
// trace.
void wsock32_WSAFDIsSet(Marshaler& m) {
    GuestAddr set_ptr = m.arg_ptr(1);
    if (!set_ptr) { m.set_return(0); return; }
    auto count_res = m.read_u32(set_ptr);
    if (count_res.is_err()) { m.set_return(0); return; }
    u32 count = count_res.value();
    constexpr u32 kMaxFdSet = 65536u;
    if (count > kMaxFdSet) count = kMaxFdSet;
    const bool is64 = m.cpu_is_64bit();
    const u32 arr_off = is64 ? 8u : 4u;
    const u32 stride = is64 ? 8u : 4u;
    const u64 sock = is64 ? m.arg(0) : (m.arg(0) & 0xFFFFFFFFull);
    for (u32 i = 0; i < count; ++i) {
        u64 entry = 0;
        if (is64) {
            auto r = m.read_u64(set_ptr + arr_off + i * stride);
            if (r.is_err()) continue;
            entry = r.value();
        } else {
            auto r = m.read_u32(set_ptr + arr_off + i * stride);
            if (r.is_err()) continue;
            entry = r.value();
        }
        if (entry == sock) { m.set_return(1); return; }
    }
    m.set_return(0);
}

// Rows are in registration order (thunk addresses follow it).
constexpr ExportRow<Ws2Manager> kWsock32Exports[] = {
    // ---- BSD socket block (ordinals shared with ws2_32) ----
    row<Ws2Manager, impl_accept>("accept", 1, 12),
    row<Ws2Manager, impl_bind>("bind", 2, 12),
    row<Ws2Manager, impl_closesocket>("closesocket", 3, 4),
    row<Ws2Manager, impl_connect>("connect", 4, 12),
    row<Ws2Manager, impl_getpeername>("getpeername", 5, 12),
    row<Ws2Manager, impl_getsockname>("getsockname", 6, 12),
    row<Ws2Manager, impl_getsockopt>("getsockopt", 7, 20),
    row<Ws2Manager, impl_htonl>("htonl", 8, 4),
    row<Ws2Manager, impl_htons>("htons", 9, 4),

    // ---- The three that differ from ws2_32 ----
    row<Ws2Manager, impl_inet_addr>("inet_addr", 10, 4),
    row<Ws2Manager, impl_inet_ntoa>("inet_ntoa", 11, 4),
    row<Ws2Manager, impl_ioctlsocket>("ioctlsocket", 12, 12),

    row<Ws2Manager, impl_listen>("listen", 13, 8),
    row<Ws2Manager, impl_ntohl>("ntohl", 14, 4),
    row<Ws2Manager, impl_ntohs>("ntohs", 15, 4),
    row<Ws2Manager, impl_recv>("recv", 16, 16),
    row<Ws2Manager, impl_recvfrom>("recvfrom", 17, 24),
    row<Ws2Manager, impl_select>("select", 18, 20),
    row<Ws2Manager, impl_send>("send", 19, 16),
    row<Ws2Manager, impl_sendto>("sendto", 20, 24),
    row<Ws2Manager, impl_setsockopt>("setsockopt", 21, 20),
    row<Ws2Manager, impl_shutdown>("shutdown", 22, 8),
    row<Ws2Manager, impl_socket>("socket", 23, 12),

    // ---- Name/protocol/service resolvers (ordinals shared with ws2_32) ----
    row<Ws2Manager, impl_gethostbyaddr>("gethostbyaddr", 51, 12),
    row<Ws2Manager, impl_gethostbyname>("gethostbyname", 52, 4),
    row<Ws2Manager, impl_getprotobyname>("getprotobyname", 53, 4),
    row<Ws2Manager, impl_getprotobynumber>("getprotobynumber", 54, 4),
    row<Ws2Manager, impl_getservbyname>("getservbyname", 55, 8),
    row<Ws2Manager, impl_getservbyport>("getservbyport", 56, 8),
    row<Ws2Manager, impl_gethostname>("gethostname", 57, 8),

    // ---- Winsock 1.1 startup/error surface ----
    row<Ws2Manager, impl_WSAGetLastError>("WSAGetLastError", 111, 0),
    row<Ws2Manager, impl_WSASetLastError>("WSASetLastError", 112, 4),
    row<Ws2Manager, impl_WSAStartup>("WSAStartup", 115, 8),
    row<Ws2Manager, impl_WSACleanup>("WSACleanup", 116, 0),

    // Native export metadata is captured by automation_export_ordinals_probe.
    // Guests import AcceptEx by ordinal for an HTTP listener; a miss leaves
    // the listen socket with no posted accepts.
    row<Ws2Manager, ws2_AcceptEx>("AcceptEx", 1141, 32),
    row<Ws2Manager, ws2_GetAcceptExSockaddrs>("GetAcceptExSockaddrs", 1142, 32),

    // ord 151: __WSAFDIsSet(SOCKET, fd_set*) -- pointer-width SOCKET slots.
    row<Ws2Manager, wsock32_WSAFDIsSet>("__WSAFDIsSet", 151, 8),
    // ord 101: WSAAsyncSelect (wsock32 forwards it to ws2_32).
    row<Ws2Manager, ws2_32_WSAAsyncSelect>("WSAAsyncSelect", 101, 16),
};

}  // namespace

DllExports create_wsock32_thunks(Ws2Manager& mgr) {
    DllExports exports;
    exports.entries.reserve(48);

    append_rows(exports, kWsock32Exports, mgr);

    if (auto* recorder = networking::start_net_recorder()) record_socket_calls(exports, mgr, *recorder);
    return exports;
}

} // namespace vitreo::winapi::ws2_32
