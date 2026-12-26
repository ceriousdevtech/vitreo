/// @file icmp.cpp
/// @brief IcmpCreateFile, IcmpSendEcho, IcmpSendEcho2 and their IPv6
///        counterparts. The host side is icmp_exchange.cpp.
///
/// Contract: Learn (icmpapi.h) plus tools/oracle_probe/icmp_*_probe and
/// iphlp_legacy_probe, whose lines the comments name.

#include "icmp_exchange.hpp"
#include "iphlpapi_internal.hpp"
#include "iphlpapi_state.hpp"

namespace vitreo::winapi::inline iphlpapi {

namespace {

constexpr u32 ERROR_INVALID_NETNAME = 1214;
constexpr u32 STATUS_TIMEOUT = 0x00000102;
constexpr u32 STATUS_BUFFER_TOO_SMALL = 0xC0000023;
constexpr u32 STATUS_UNSUCCESSFUL = 0xC0000001;
constexpr u32 STATUS_NETWORK_UNREACHABLE = 0xC000023C;
constexpr u32 STATUS_HOST_UNREACHABLE = 0xC000023D;
constexpr u32 kIcmpReservedOffset = 14;   // ICMP_ECHO_REPLY.Reserved
constexpr u32 kIcmp6StatusOffset = 28;    // ICMPV6_ECHO_REPLY.Status

u32 create_error(int error) {
    switch (error) {
    case EAFNOSUPPORT: case EPROTONOSUPPORT: return ERROR_NOT_SUPPORTED;
    case ENOMEM: case ENOBUFS: case EMFILE: case ENFILE: return error_codes::ERROR_NOT_ENOUGH_MEMORY;
    default: return kIP_GENERAL_FAILURE;
    }
}

/// IO_STATUS_BLOCK.Status of a completed request (silent_apc,
/// echo2_no_room_apc; the unreachable ones are ntstatus.h's names for them).
u32 completion_status(const IcmpResult& result) {
    if (result.count != 0) return 0;
    switch (result.status) {
    case kIP_REQ_TIMED_OUT: return STATUS_TIMEOUT;
    case kIP_GENERAL_FAILURE: case kIP_BUF_TOO_SMALL: return STATUS_BUFFER_TOO_SMALL;
    case kIP_DEST_NET_UNREACHABLE: return STATUS_NETWORK_UNREACHABLE;
    case kIP_DEST_HOST_UNREACHABLE: return STATUS_HOST_UNREACHABLE;
    default: return STATUS_UNSUCCESSFUL;
    }
}

bool own_address(u32 address) {
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) return true;  // bind decides
    bool found = false;
    for (const auto* at = list; at != nullptr && !found; at = at->ifa_next) {
        found = at->ifa_addr != nullptr && at->ifa_addr->sa_family == AF_INET &&
                reinterpret_cast<const sockaddr_in*>(at->ifa_addr)->sin_addr.s_addr == address;
    }
    ::freeifaddrs(list);
    return found;
}

/// A broadcast or multicast destination, which several hosts may answer.
bool several_may_answer(u32 destination) {
    if (IN_MULTICAST(ntohl(destination)) || destination == INADDR_BROADCAST) return true;
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) return false;
    bool found = false;
    for (const auto* at = list; at != nullptr && !found; at = at->ifa_next) {
        found = (at->ifa_flags & IFF_BROADCAST) != 0 && at->ifa_broadaddr != nullptr &&
                at->ifa_broadaddr->sa_family == AF_INET &&
                reinterpret_cast<const sockaddr_in*>(at->ifa_broadaddr)->sin_addr.s_addr == destination;
    }
    ::freeifaddrs(list);
    return found;
}

/// The guest's IP_OPTION_INFORMATION. Returns the error of the call, or 0.
/// @p refused: the request itself fails with IP_GENERAL_FAILURE.
u32 read_options(Marshaler& m, GuestAddr at, IcmpEcho& echo, bool& refused) {
    std::array<u8, 16> header{};
    const usize bytes = echo.wide ? kIcmpOptionSize64 : kIcmpOptionSize32;
    if (!m.memory().read_bytes(at, header.data(), bytes).is_ok()) return error_codes::ERROR_NOACCESS;
    echo.has_options = true;
    echo.ttl = header[0];  // Tos is ignored by Windows (Learn)
    echo.dont_fragment = (header[2] & kIP_FLAG_DF) != 0;
    if (echo.six) return 0;
    if (header[3] != 0) {
        // Oracle confirms native pointer width, including +8 on x64, despite
        // Learn's confusing reference to INFORMATION32.
        const GuestAddr data = echo.wide ? m.memory().read_u64(at + 8).value_or(0)
                                         : m.memory().read_u32(at + 4).value_or(0);
        echo.options.resize(header[3]);
        if (!data || !m.memory().read_bytes(data, echo.options.data(), echo.options.size()).is_ok()) {
            return error_codes::ERROR_NOACCESS;
        }
    }
    if (echo.reply_size < icmp_reply_header(false, echo.wide) + echo.data.size() ||
        echo.options.size() > 40) {
        return 0;  // icmp_exchange refuses it
    }
    if (echo.ttl == 0) {
        // Windows emits TTL zero (oracle observes a local TTL-expired reply).
        // Darwin's unprivileged IP_TTL socket option rejects zero; substituting
        // the default TTL would silently send a materially different packet.
        icmp_unsupported("zero TTL requires a raw IPv4 header transport");
        return ERROR_NOT_SUPPORTED;
    }
    if (header[2] & kIP_FLAG_REVERSE) {
        icmp_unsupported("IP_FLAG_REVERSE source route construction");
        return ERROR_NOT_SUPPORTED;
    }
    // Source routing requires Windows' first-hop rewrite, not blindly passing
    // bytes to a different host IP stack. Reject it until that contract exists.
    for (usize i = 0; i < echo.options.size();) {
        const u8 type = echo.options[i];
        if (type == IPOPT_EOL) break;
        if (type == IPOPT_NOP) { ++i; continue; }
        if (type == IPOPT_LSRR || type == IPOPT_SSRR) {
            icmp_unsupported("IPv4 loose/strict source-route option rewrite");
            return ERROR_NOT_SUPPORTED;
        }
        if (i + 1 >= echo.options.size() || echo.options[i + 1] < 2 ||
            echo.options[i + 1] > echo.options.size() - i) {
            refused = true;
            return 0;
        }
        i += echo.options[i + 1];
    }
    // RFC 791 pads the options area to a 32-bit boundary with end-of-list
    // zeros. Windows accepts a one-byte EOL option; Darwin requires padding.
    echo.options.resize((echo.options.size() + 3u) & ~usize{3}, 0);
    return 0;
}

bool read_sockaddr6(Marshaler& m, GuestAddr at, in6_addr& address, u32& scope) {
    return at != 0 && m.memory().read_bytes(at + 8, reinterpret_cast<u8*>(&address), 16).is_ok() &&
           m.memory().read_bytes(at + 24, reinterpret_cast<u8*>(&scope), 4).is_ok();
}

} // namespace

// ---------------------------------------------------------------------------
// Requests that complete on another thread
// ---------------------------------------------------------------------------

IphlpapiManager::IcmpState::~IcmpState() {
    std::unique_lock lock(async_mutex);
    if (stop_write >= 0) ::close(stop_write);
    async_idle.wait(lock, [&] { return async_running == 0; });
    if (stop_read >= 0) ::close(stop_read);
}

bool IphlpapiManager::IcmpState::begin_async() {
    std::lock_guard lock(async_mutex);
    if (stop_read < 0) {
        int ends[2];
        if (::pipe(ends) != 0) return false;
        for (const int end : ends) (void)::fcntl(end, F_SETFD, FD_CLOEXEC);
        stop_read = ends[0];
        stop_write = ends[1];
    }
    ++async_running;
    return true;
}

void IphlpapiManager::IcmpState::end_async() {
    std::lock_guard lock(async_mutex);
    --async_running;
    async_idle.notify_all();
}

GuestAddr IphlpapiManager::icmp_status_block(bool wide) {
    // Windows keeps the IO_STATUS_BLOCK the routine gets in memory of its own.
    // The routine may run long after the handle is closed (silent_close_apc),
    // so a block is freed when 1024 later requests have been made.
    if (m_heap == nullptr) return 0;
    const u64 heap = m_heap->get_process_heap();
    const GuestAddr block = m_heap->heap_alloc(heap, 0, wide ? 16 : 8);
    if (block == 0) return 0;
    std::lock_guard lock(m_icmp->mutex);
    m_icmp->status_blocks.push_back(block);
    if (m_icmp->status_blocks.size() > 1024) {
        (void)m_heap->heap_free(heap, 0, m_icmp->status_blocks.front());
        m_icmp->status_blocks.pop_front();
    }
    return block;
}

void IphlpapiManager::create_icmp_handle(Marshaler& m, bool six) {
    const int fd = six ? ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6)
                       : ::socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
    if (fd < 0) {
        winapi::set_last_error(create_error(errno));
        m.set_return(m.cpu_is_64bit() ? ~u64{0} : u64{0xffffffffu});
        return;
    }
    ::close(fd);  // the host lets this process ping; each request has its own
    auto open = std::make_shared<IcmpState::Open>();
    open->six = six;
    std::lock_guard lock(m_icmp->mutex);
    const u64 handle = m_icmp->next++;
    m_icmp->handles.emplace(handle, std::move(open));
    winapi::set_last_error(NO_ERROR);
    m.set_return(handle);
}

void IphlpapiManager::impl_IcmpCreateFile(Marshaler& m) { create_icmp_handle(m, false); }
void IphlpapiManager::impl_Icmp6CreateFile(Marshaler& m) { create_icmp_handle(m, true); }

void IphlpapiManager::impl_IcmpCloseHandle(Marshaler& m) {
    std::shared_ptr<IcmpState::Open> open;
    {
        std::lock_guard lock(m_icmp->mutex);
        const auto found = m_icmp->handles.find(m.arg(0));
        if (found == m_icmp->handles.end()) {
            winapi::set_last_error(ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
        open = found->second;
        m_icmp->handles.erase(found);
    }
    // Windows waits for the calls already issued on this handle, synchronous
    // or not; closing does not manufacture aborted echo results
    // (icmp_close_concurrency_probe; silent_close: fast=0).
    std::unique_lock lock(open->mutex);
    open->idle.wait(lock, [&] { return open->active == 0; });
    m.set_return(1); // Successful close preserves last error.
}

/// The arguments of the four send functions.
struct IphlpapiManager::EchoCall {
    bool six = false;
    u64 handle = 0;
    GuestAddr event = 0, routine = 0;
    u64 context = 0;
    u32 from4 = 0, to4 = 0;
    GuestAddr from6 = 0, to6 = 0;
    GuestAddr data = 0;
    u16 size = 0;
    GuestAddr options = 0, reply = 0;
    u32 reply_size = 0, timeout = 0;
};

void IphlpapiManager::send_echo(Marshaler& m, const EchoCall& call) {
    const auto fail = [&](u32 error) { winapi::set_last_error(error); m.set_return(0); };
    std::shared_ptr<IcmpState::Open> open;
    {
        std::lock_guard lock(m_icmp->mutex);
        const auto found = m_icmp->handles.find(call.handle);
        if (found == m_icmp->handles.end() || found->second->six != call.six) {
            return fail(ERROR_INVALID_PARAMETER);
        }
        open = found->second;
        std::lock_guard operation_lock(open->mutex);
        ++open->active;
    }
    struct Operation {
        explicit Operation(std::shared_ptr<IcmpState::Open> use) : open(std::move(use)) {}
        Operation(Operation&&) = default;
        ~Operation() {
            if (!open) return;
            std::lock_guard lock(open->mutex);
            --open->active;
            open->idle.notify_all();
        }
        std::shared_ptr<IcmpState::Open> open;
    } operation{std::move(open)};

    IcmpEcho echo;
    echo.wide = m.cpu_is_64bit();
    echo.six = call.six;
    echo.reply = call.reply;
    echo.reply_size = call.reply_size;
    echo.timeout_ms = call.timeout;
    if (!call.reply || call.reply_size < icmp_reply_header(call.six, echo.wide) ||
        !m.memory().guest_can_write(call.reply, call.reply_size)) {
        return fail(ERROR_INVALID_PARAMETER);  // echo2_short_reply, v6_short_reply
    }
    echo.data.resize(call.size);
    if (call.size && (!call.data || !m.memory().read_bytes(call.data, echo.data.data(), call.size).is_ok())) {
        return fail(error_codes::ERROR_NOACCESS);
    }
    bool refused = false;
    if (call.options != 0) {
        if (const u32 error = read_options(m, call.options, echo, refused)) return fail(error);
    }
    if (call.six) {
        if (!read_sockaddr6(m, call.from6, echo.from6, echo.from_scope) ||
            !read_sockaddr6(m, call.to6, echo.to6, echo.to_scope)) {
            return fail(ERROR_INVALID_PARAMETER);
        }
    } else {
        echo.from4.s_addr = call.from4;
        echo.to4.s_addr = call.to4;
        if (call.from4 != 0 && !own_address(call.from4)) return fail(ERROR_INVALID_NETNAME);  // echo2ex_bad_source
    }
    if (call.six ? IN6_IS_ADDR_MULTICAST(&echo.to6) : several_may_answer(call.to4)) {
        icmp_unsupported("multicast/broadcast multiple-reply collection");
        return fail(ERROR_NOT_SUPPORTED);
    }

    if (call.event == 0 && call.routine == 0) {
        const IcmpResult result = refused ? icmp_failure(echo, kIP_GENERAL_FAILURE)
                                          : icmp_exchange(echo, -1);
        if (!m.memory().write_bytes(call.reply, result.image.data(), result.image.size()).is_ok()) {
            return fail(error_codes::ERROR_NOACCESS);
        }
        winapi::set_last_error(result.count != 0 ? NO_ERROR : result.status);
        m.set_return(result.count);
        return;
    }

    // An event goes before a routine (echo2_both). It is not reset
    // (silent_event).
    SyncManager* const sync = m_notifications->sync;
    const GuestAddr block = call.event == 0 ? icmp_status_block(echo.wide) : 0;
    if ((call.event != 0 ? sync == nullptr : (m_threads == nullptr || block == 0)) ||
        !m_icmp->begin_async()) {
        return fail(error_codes::ERROR_NOT_ENOUGH_MEMORY);
    }
    std::thread([operation = std::move(operation), echo = std::move(echo), refused, call, block, sync,
                 threads = m_threads, state = m_icmp.get(), memory = &m.memory(),
                 tid = ThreadManager::get_current_thread_id_static()]() mutable {
        ::pthread_setname_np("vitreo-icmp-echo");
        IcmpResult result = refused ? icmp_failure(echo, kIP_GENERAL_FAILURE)
                                    : icmp_exchange(echo, state->stop_read);
        if (!result.aborted) {
            // IcmpParseReplies takes the number of replies from here
            // (echo2_event reserved=1).
            const u16 count = static_cast<u16>(result.count);
            if (!echo.six) std::memcpy(result.image.data() + kIcmpReservedOffset, &count, 2);
            (void)memory->write_bytes(call.reply, result.image.data(), result.image.size());
            if (call.event != 0) {
                (void)sync->set_event(static_cast<Handle>(call.event));
            } else {
                const u32 status = completion_status(result);
                if (echo.wide) {
                    (void)memory->write_u64(block, status);
                    (void)memory->write_u64(block + 8, result.image.size());
                } else {
                    (void)memory->write_u32(block, status);
                    (void)memory->write_u32(block + 4, static_cast<u32>(result.image.size()));
                }
                (void)threads->queue_apc3_for_thread(tid, call.routine, call.context, block, 0);
            }
        }
        { const Operation done = std::move(operation); }
        state->end_async();
    }).detach();
    fail(error_codes::ERROR_IO_PENDING);
}

void IphlpapiManager::impl_IcmpSendEcho(Marshaler& m) {
    // DWORD IcmpSendEcho(HANDLE, IPAddr, LPVOID, WORD, PIP_OPTION_INFORMATION,
    //                    LPVOID, DWORD, DWORD)
    send_echo(m, {.handle = m.arg(0), .to4 = static_cast<u32>(m.arg(1)), .data = m.arg_ptr(2),
                  .size = static_cast<u16>(m.arg(3)), .options = m.arg_ptr(4), .reply = m.arg_ptr(5),
                  .reply_size = m.arg32(6), .timeout = m.arg32(7)});
}

void IphlpapiManager::impl_IcmpSendEcho2(Marshaler& m) {
    // DWORD IcmpSendEcho2(HANDLE, HANDLE Event, PIO_APC_ROUTINE, PVOID, IPAddr,
    //                     LPVOID, WORD, PIP_OPTION_INFORMATION, LPVOID, DWORD, DWORD)
    send_echo(m, {.handle = m.arg(0), .event = m.arg_ptr(1), .routine = m.arg_ptr(2),
                  .context = m.arg_ptr(3), .to4 = m.arg32(4), .data = m.arg_ptr(5),
                  .size = static_cast<u16>(m.arg(6)), .options = m.arg_ptr(7), .reply = m.arg_ptr(8),
                  .reply_size = m.arg32(9), .timeout = m.arg32(10)});
}

void IphlpapiManager::impl_IcmpSendEcho2Ex(Marshaler& m) {
    // IcmpSendEcho2 with the source address before the destination.
    send_echo(m, {.handle = m.arg(0), .event = m.arg_ptr(1), .routine = m.arg_ptr(2),
                  .context = m.arg_ptr(3), .from4 = m.arg32(4), .to4 = m.arg32(5), .data = m.arg_ptr(6),
                  .size = static_cast<u16>(m.arg(7)), .options = m.arg_ptr(8), .reply = m.arg_ptr(9),
                  .reply_size = m.arg32(10), .timeout = m.arg32(11)});
}

void IphlpapiManager::impl_Icmp6SendEcho2(Marshaler& m) {
    // DWORD Icmp6SendEcho2(HANDLE, HANDLE Event, PIO_APC_ROUTINE, PVOID,
    //   sockaddr_in6* source, sockaddr_in6* destination, LPVOID, WORD,
    //   PIP_OPTION_INFORMATION, LPVOID, DWORD, DWORD)
    send_echo(m, {.six = true, .handle = m.arg(0), .event = m.arg_ptr(1), .routine = m.arg_ptr(2),
                  .context = m.arg_ptr(3), .from6 = m.arg_ptr(4), .to6 = m.arg_ptr(5),
                  .data = m.arg_ptr(6), .size = static_cast<u16>(m.arg(7)), .options = m.arg_ptr(8),
                  .reply = m.arg_ptr(9), .reply_size = m.arg32(10), .timeout = m.arg32(11)});
}

void IphlpapiManager::impl_IcmpParseReplies(Marshaler& m) {
    // DWORD IcmpParseReplies(LPVOID ReplyBuffer, DWORD ReplySize). The first
    // call takes the count (parse_again: 0); with none, the last error is the
    // status of the request (echo2_no_room, silent_apc, parse_empty).
    const GuestAddr reply = m.arg_ptr(0);
    if (m.arg32(1) < icmp_reply_header(false, m.cpu_is_64bit()) || !guest_writable(m, reply, kIcmpReplySize32)) {
        winapi::set_last_error(ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const u16 count = m.read_u16(reply + kIcmpReservedOffset).value_or(0);
    if (count == 0) winapi::set_last_error(m.read_u32(reply + 4).value_or(0));
    else (void)m.memory().write_u16(reply + kIcmpReservedOffset, 0);
    m.set_return(count);
}

void IphlpapiManager::impl_Icmp6ParseReplies(Marshaler& m) {
    // One reply at most, there when its status is success (v6_parse_again,
    // v6_parse_garbage).
    const GuestAddr reply = m.arg_ptr(0);
    const u32 header = icmp_reply_header(true, m.cpu_is_64bit());
    if (m.arg32(1) < header || !guest_writable(m, reply, header)) {
        winapi::set_last_error(ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const u32 status = m.read_u32(reply + kIcmp6StatusOffset).value_or(kIP_GENERAL_FAILURE);
    if (status != 0) winapi::set_last_error(status);
    m.set_return(status == 0 ? 1 : 0);
}

} // namespace vitreo::winapi::iphlpapi
