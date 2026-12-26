/// @file begin_overlapped_recv.cpp
/// @brief Ws2Manager::begin_overlapped_recv and Ws2Manager::serve_pending_recvs_locked
///
/// Starts an overlapped receive on a socket, for an OVERLAPPED or a raw NT
/// request, completing it at once or queueing it for the socket reactor,
/// which serves each socket's queued receives when the socket is readable.

#include "ws2_32.hpp"
#include "winapi/networking/ws2_32/ws2_32_internal.hpp"
#include "winapi/networking/ws2_32/ws2_net_record.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/core/marshaler.hpp"
#include "ipc/ipc_gate.hpp"
#include "core/memory/guest_memory.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <memory>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#endif

// BSD socket headers
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <poll.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>

namespace vitreo::winapi::inline ws2_32 {

namespace {

using GuestBufs = std::vector<std::pair<GuestAddr, u32>>;

// An OVERLAPPED reads STATUS_PENDING while the request is outstanding;
// a raw NT request leaves its IO_STATUS_BLOCK untouched until it
// completes (afd_recv_probe blocking_waits: iosb unchanged).
[[gnu::always_inline]] inline bool write_pending_status_block(
    Ws2Manager& self, GuestMemory* memory, GuestAddr overlapped,
    bool is_64bit) {
    const auto pending_write = is_64bit
        ? memory->write_u64(overlapped, STATUS_PENDING)
        : memory->write_u32(overlapped, STATUS_PENDING);
    const auto count_write = is_64bit
        ? memory->write_u64(overlapped + 8, 0)
        : memory->write_u32(overlapped + 4, 0);
    if (pending_write.is_err() || count_write.is_err()) {
        self.set_last_error(WSAEFAULT);
        return false;
    }
    return true;
}

[[gnu::always_inline]] inline size_t total_guest_buffer_length(
    const GuestBufs& guest_bufs) {
    size_t total_len = 0;
    for (const auto& [ptr, len] : guest_bufs) {
        (void)ptr;
        total_len += len;
    }
    return total_len;
}

}  // namespace

// WSARecvFrom's lpFrom/lpFromlen. Windows fills these when the receive
// COMPLETES, so the reactor has to do it too, not just the
// immediate path (Microsoft Learn, WSARecvFrom).
struct FromPublisher {
    GuestMemory* memory;
    GuestAddr from_ptr;
    GuestAddr fromlen_ptr;

    void operator()(const sockaddr_storage& ss) const {
        if (!memory || from_ptr == 0 || fromlen_ptr == 0) return;
        if (networking::net_recorder() != nullptr) [[unlikely]] note_recorded_peer(ss);
        const auto cap = memory->read_u32(fromlen_ptr);
        if (cap.is_err() || cap.value() == 0) return;
        const u32 written =
            write_win_sockaddr(*memory, from_ptr, cap.value(), ss);
        if (written != 0) (void)memory->write_u32(fromlen_ptr, written);
    }
};

// WSARecvMsg's WSAMSG.Control / dwFlags, published when the receive
// COMPLETES (ws2_msg_control.cpp). Returns the Windows MSG_* output flags:
// MSG_TRUNC for a datagram longer than the buffers, MSG_CTRUNC when the
// control image did not fit -- either one fails the receive with
// WSAEMSGSIZE (ws2_msg_probe v4_recv_trunc / v4_recv_ctl_small).
struct ControlPublisher {
    GuestMemory* memory;
    GuestAddr control_ptr;
    u32 control_capacity;
    GuestAddr control_len_ptr;
    GuestAddr msg_flags_ptr;
    bool is_64bit;
    u32 recv_ctl_mask;
    int host_family;

    u32 operator()(const struct msghdr& native_msg) const {
        u32 windows_flags = 0;
        if ((native_msg.msg_flags & MSG_TRUNC) != 0) windows_flags |= 0x0100;
        if (!memory || control_len_ptr == 0) return windows_flags;
        const std::vector<u8> image = ws2_build_recv_control(
            native_msg, recv_ctl_mask, is_64bit, host_family);
        const Ws2ControlPublish pub = ws2_publish_recv_control(
            *memory, is_64bit, control_ptr, control_capacity, image);
        if (pub.truncated) windows_flags |= 0x0200;
        (void)memory->write_u32(control_len_ptr, pub.control_len);
        if (msg_flags_ptr != 0) (void)memory->write_u32(msg_flags_ptr, windows_flags);
        return windows_flags;
    }
};

// Everything the reactor needs to serve a receive once the call has returned.
struct PendingRecvRequest {
    u32 guest_socket;
    int native_fd;
    GuestAddr overlapped;
    bool is_64bit;
    int recv_flags;
    GuestMemory* memory;
    GuestBufs guest_bufs;
    size_t total_len;
    FromPublisher publish_from;
    ControlPublisher publish_control;
    GuestAddr from_ptr;
    GuestAddr control_len_ptr;
    GuestAddr completion_routine;
    u32 issuing_tid;
    bool stream_ordered;
    bool zero_length;
};

GuestAddr pending_recv_overlapped(const PendingRecvRequest& request) {
    return request.overlapped;
}

namespace {

[[gnu::always_inline]] inline int host_socket_family(int native_fd) {
    int host_family = AF_UNSPEC;
    {
        sockaddr_storage local{};
        socklen_t ll = sizeof(local);
        if (::getsockname(native_fd, reinterpret_cast<sockaddr*>(&local), &ll) == 0) {
            host_family = local.ss_family;
        }
    }
    return host_family;
}

[[gnu::always_inline]] inline void copy_host_to_guest(
    GuestMemory* memory, const GuestBufs& bufs, const char* host,
    ssize_t rc) {
    if (rc <= 0 || !host) return;
    ssize_t rem = rc;
    size_t off = 0;
    for (const auto& [ptr, len] : bufs) {
        if (rem <= 0 || !ptr) break;
        const size_t n = static_cast<size_t>(
            std::min(static_cast<ssize_t>(len), rem));
        (void)memory->write_bytes(
            ptr, reinterpret_cast<const Byte*>(host + off), n);
        off += n;
        rem -= static_cast<ssize_t>(n);
    }
}

// The non-blocking probe received data: complete the request now.
[[gnu::always_inline]] inline bool complete_immediate_recv(
    Ws2Manager& self, Marshaler& m, GuestMemory* memory, u32 guest_socket,
    GuestAddr overlapped, bool is_64bit, const GuestBufs& guest_bufs,
    const char* host, ssize_t rc, const FromPublisher& publish_from,
    const ControlPublisher& publish_control,
    const struct sockaddr_storage& probe_ss, const struct msghdr& msg,
    bool stream_ordered, GuestAddr bytes_recvd_ptr,
    GuestAddr completion_routine, u32 issuing_tid,
    bool* completed_immediately) {
    copy_host_to_guest(memory, guest_bufs, host, rc);
    publish_from(probe_ss);
    const u32 out_flags = publish_control(msg);
    const bool datagram_truncated =
        !stream_ordered && (out_flags & 0x0300u) != 0;
    const u32 transferred = static_cast<u32>(rc);
    (void)self.consume_pending_socket_io(overlapped);
    if (datagram_truncated) {
        // A datagram that did not fit completes with STATUS_BUFFER_OVERFLOW
        // and the call reports WSA_IO_PENDING, even though the OVERLAPPED
        // is already complete and hEvent signalled when it returns
        // (ws2_ovres_probe recvfrom_trunc_immediate).
        self.notify_overlapped_completion(
            static_cast<Handle>(guest_socket), transferred, overlapped,
            is_64bit, ws2_wsa_error_to_ntstatus(WSAEMSGSIZE), WSAEMSGSIZE,
            false, completion_routine, issuing_tid);
        self.set_last_error(WSA_IO_PENDING);
        return true;
    }
    // Learn: immediate completion returns 0 and updates
    // *lpNumberOfBytesRecvd; Internal/InternalHigh are already final and
    // hEvent already signalled when the call returns (ws2_ovres_probe
    // recv_immediate: internal=0 internalhigh=3 sig=1), and a completion
    // routine is queued as an APC (rt_recv_immediate: rc=0).
    if (bytes_recvd_ptr) (void)m.write_u32(bytes_recvd_ptr, transferred);
    ipc::ipc_log(
        "WSARecv socket=0x%x ov=0x%llx -> immediate=%u",
        guest_socket, static_cast<unsigned long long>(overlapped),
        transferred);
    self.notify_overlapped_completion(
        static_cast<Handle>(guest_socket), transferred, overlapped,
        is_64bit, STATUS_SUCCESS, 0, /*completed_synchronously=*/true,
        completion_routine, issuing_tid);
    self.set_last_error(0);
    if (completed_immediately) *completed_immediately = true;
    return true;
}

// The non-blocking probe failed with a real error: the request never pends.
bool fail_immediate_recv(Ws2Manager& self, u32 guest_socket,
                         GuestAddr overlapped, ssize_t rc, int recv_errno) {
    diagnose_recv(guest_socket, rc, recv_errno);
    (void)self.consume_pending_socket_io(overlapped);
    self.set_last_error(Ws2Manager::errno_to_wsa(recv_errno));
    return false;
}

// Hand a pending receive to the reactor. False (last error set) when the
// reactor cannot run.
bool queue_pending_recv(Ws2Manager& self,
                        std::shared_ptr<PendingRecvRequest> request) {
    const u32 guest_socket = request->guest_socket;
    const GuestAddr overlapped = request->overlapped;
    int err = 0;
    {
        std::lock_guard<std::mutex> lock(self.m_overlapped_socket_io_mutex);
        // CancelIoEx / closesocket since the probe already completed it.
        if (!self.m_pending_socket_io.contains(overlapped)) return true;
        self.m_pending_recvs[guest_socket].push_back(std::move(request));
        err = self.wake_socket_io_locked(guest_socket);
        if (err != 0) (void)self.consume_pending_socket_io_locked(overlapped);
    }
    if (err == 0) return true;
    static std::atomic<bool> once{false};
    if (!once.exchange(true)) {
        std::fprintf(stderr,
                     "[vitreo] ws2_32!WSARecv: socket reactor unavailable "
                     "(errno=%d); overlapped receives that would pend fail\n",
                     err);
    }
    self.set_last_error(Ws2Manager::errno_to_wsa(err));
    return false;
}

// What a receive without a buffer finds.
enum class ZeroLength { Blocked, Ready, Failed };

// Readable completes it and takes nothing. The report of an undeliverable
// datagram fails it, and is taken (ws2_udp_unreach_probe len0_ov_*); `from`
// then names the address.
ZeroLength look_zero_length(Ws2Manager& self, u32 guest_socket, int native_fd,
                            const FromPublisher& publish_from, int& err) {
    const auto take_report = [&](DatagramErrors::Take which) {
        const auto report = self.datagram_errors().take(guest_socket, which, false);
        if (!report) return false;
        publish_from(report->peer);
        err = ECONNRESET;
        return true;
    };
    if (take_report(DatagramErrors::Take::NextInLine)) return ZeroLength::Failed;
    struct pollfd pfd{};
    pfd.fd = native_fd;
    pfd.events = POLLIN | POLLHUP | POLLERR;
    int pr = 0;
    do {
        pr = ::poll(&pfd, 1, 0);
    } while (pr < 0 && errno == EINTR);
    if (pr < 0) {
        err = errno;
        return ZeroLength::Failed;
    }
    if (pr > 0 && (!self.datagram_errors().tracked(guest_socket) ||
                   ws2_datagram_readable(self, guest_socket, native_fd))) {
        return ZeroLength::Ready;
    }
    return take_report(DatagramErrors::Take::First) ? ZeroLength::Failed
                                                    : ZeroLength::Blocked;
}

// Windows: a zero-length WSARecv completes when the socket is readable
// without consuming bytes. recvmsg with empty iovecs returns 0 immediately
// on macOS and would spin an IOCP read loop.
[[gnu::always_inline]] inline bool begin_zero_length_recv(
    Ws2Manager& self, Marshaler& m, u32 guest_socket, int native_fd,
    GuestAddr overlapped, bool is_64bit, GuestAddr bytes_recvd_ptr,
    GuestAddr completion_routine, u32 issuing_tid,
    const FromPublisher& publish_from, bool* completed_immediately) {
    int err = 0;
    const ZeroLength found =
        look_zero_length(self, guest_socket, native_fd, publish_from, err);
    if (found == ZeroLength::Failed) {
        self.set_last_error(Ws2Manager::errno_to_wsa(err));
        return false;
    }
    if (found == ZeroLength::Ready) {
        // ws2_ovres_probe zero_recv_queued / zero_recv_queued_left: with data
        // queued it completes at once (rc=0, 0 bytes, Internal 0, hEvent
        // signalled) and the data stays queued.
        if (bytes_recvd_ptr) (void)m.write_u32(bytes_recvd_ptr, 0);
        self.notify_overlapped_completion(
            static_cast<Handle>(guest_socket), 0, overlapped, is_64bit,
            STATUS_SUCCESS, 0, /*completed_synchronously=*/true,
            completion_routine, issuing_tid);
        self.set_last_error(0);
        if (completed_immediately) *completed_immediately = true;
        return true;
    }
    // Pending until readable (zero_recv_empty, zero_recv_data_arrived,
    // zero_recv_fin_wait); leave *lpNumberOfBytesRecvd alone (Learn).
    {
        std::lock_guard<std::mutex> lock(self.m_overlapped_socket_io_mutex);
        self.track_pending_socket_io(guest_socket, overlapped, issuing_tid, completion_routine, is_64bit);
    }
    if (!queue_pending_recv(
            self, std::make_shared<PendingRecvRequest>(PendingRecvRequest{
                      guest_socket, native_fd, overlapped, is_64bit, 0, nullptr,
                      {}, 0, publish_from, ControlPublisher{}, 0, 0,
                      completion_routine, issuing_tid,
                      /*stream_ordered=*/false, /*zero_length=*/true}))) {
        return false;
    }
    ipc::ipc_log(
        "WSARecv socket=0x%x ov=0x%llx total=0 -> IO_PENDING (readiness)",
        guest_socket, static_cast<unsigned long long>(overlapped));
    self.set_last_error(WSA_IO_PENDING);
    return true;
}

// The reactor took the request off the socket: publish and complete it.
[[gnu::always_inline]] inline void pending_recv_complete(
    Ws2Manager& self, const PendingRecvRequest& req, const char* buf,
    const struct sockaddr_storage& wait_ss, const struct msghdr& wait_msg,
    ssize_t got, int err) {
    if (got < 0) {
        const u32 wsa = Ws2Manager::errno_to_wsa(err);
        ipc::ipc_log(
            "WSARecv complete socket=0x%x ov=0x%llx error=%u",
            req.guest_socket,
            static_cast<unsigned long long>(req.overlapped), wsa);
        const bool undeliverable = !req.stream_ordered && err == ECONNRESET;
        if (undeliverable) req.publish_from(wait_ss);
        self.notify_overlapped_completion(
            static_cast<Handle>(req.guest_socket), 0, req.overlapped, req.is_64bit,
            undeliverable ? STATUS_PORT_UNREACHABLE : 0xC0000001u, wsa, false,
            req.completion_routine, req.issuing_tid);
        return;
    }
    req.publish_from(wait_ss);
    const u32 out_flags = req.publish_control(wait_msg);
    if (req.memory && got > 0) {
        ssize_t rem = got;
        size_t host_off = 0;
        for (const auto& [ptr, len] : req.guest_bufs) {
            if (rem <= 0 || !ptr) break;
            const size_t n = static_cast<size_t>(std::min(
                static_cast<ssize_t>(len), rem));
            (void)req.memory->write_bytes(
                ptr,
                reinterpret_cast<const Byte*>(buf +
                                              host_off),
                n);
            host_off += n;
            rem -= static_cast<ssize_t>(n);
        }
    }
    ipc::ipc_log(
        "WSARecv complete socket=0x%x ov=0x%llx bytes=%zd",
        req.guest_socket,
        static_cast<unsigned long long>(req.overlapped), got);
    // A truncated datagram completes with STATUS_BUFFER_OVERFLOW
    // and the truncated count (ws2_ovres_probe gor_trunc,
    // ws2_msg_probe ovp_recvmsg_trunc_done).
    const bool truncated =
        !req.stream_ordered && (out_flags & 0x0300u) != 0;
    self.notify_overlapped_completion(
        static_cast<Handle>(req.guest_socket),
        static_cast<u32>(got), req.overlapped, req.is_64bit,
        truncated ? ws2_wsa_error_to_ntstatus(WSAEMSGSIZE)
                  : STATUS_SUCCESS,
        truncated ? WSAEMSGSIZE : 0, false, req.completion_routine,
        req.issuing_tid);
}

// A request the reactor served under the lock, completed once it is released.
struct ServedRecv {
    enum class Kind { Received, Ready, Failed };
    std::shared_ptr<PendingRecvRequest> request;
    Kind kind = Kind::Received;
    std::vector<char> buf;
    std::vector<struct iovec> iov;
    std::vector<char> control;
    struct sockaddr_storage from {};
    struct msghdr msg {};
    ssize_t got = -1;
    int err = 0;
};

void prepare_served_recv(ServedRecv& served) {
    const PendingRecvRequest& req = *served.request;
    served.buf.resize(req.total_len ? req.total_len : 1);
    served.iov.resize(req.guest_bufs.size());
    size_t off = 0;
    for (size_t i = 0; i < req.guest_bufs.size(); ++i) {
        served.iov[i].iov_base = served.buf.data() + off;
        served.iov[i].iov_len = req.guest_bufs[i].second;
        off += req.guest_bufs[i].second;
    }
    served.control.resize(req.control_len_ptr != 0 ? 512u : 0u);
    served.msg.msg_iov = served.iov.data();
    served.msg.msg_iovlen = static_cast<int>(served.iov.size());
    if (req.from_ptr != 0) {
        served.msg.msg_name = &served.from;
        served.msg.msg_namelen = sizeof(served.from);
    }
    if (!served.control.empty()) {
        served.msg.msg_control = served.control.data();
        served.msg.msg_controllen = served.control.size();
    }
}

// Drop the queued requests the reactor must not serve: closesocket may have
// closed this guest and the host fd number been reused (never I/O on a stale
// fd; the close completes the request), and teardown cancels without a
// completion.
void drop_stale_recvs_locked(Ws2Manager& self, u32 guest_socket,
                             int native_fd) {
    auto qit = self.m_pending_recvs.find(guest_socket);
    if (qit == self.m_pending_recvs.end()) return;
    std::vector<GuestAddr> cancelled;
    std::erase_if(qit->second, [&](const std::shared_ptr<PendingRecvRequest>& req) {
        if (req->native_fd != native_fd) return true;
        const auto it = self.m_pending_socket_io.find(req->overlapped);
        if (it == self.m_pending_socket_io.end()) return true;
        if (!it->second.cancel) return false;
        cancelled.push_back(req->overlapped);
        return true;
    });
    if (qit->second.empty()) self.m_pending_recvs.erase(qit);
    for (const GuestAddr ov : cancelled) {
        (void)self.consume_pending_socket_io_locked(ov);
    }
}

std::vector<std::shared_ptr<PendingRecvRequest>> queued_recvs_locked(
    Ws2Manager& self, u32 guest_socket) {
    auto qit = self.m_pending_recvs.find(guest_socket);
    if (qit == self.m_pending_recvs.end()) return {};
    return {qit->second.begin(), qit->second.end()};
}

// Zero-length receives complete as soon as the socket is readable (or
// closed, or in error), whatever data receives are queued with them.
void serve_zero_length_locked(Ws2Manager& self, u32 guest_socket,
                              int native_fd, std::deque<ServedRecv>& served) {
    std::vector<std::shared_ptr<PendingRecvRequest>> ready;
    for (auto& req : queued_recvs_locked(self, guest_socket)) {
        if (req->zero_length) ready.push_back(std::move(req));
    }
    for (auto& req : ready) {
        int err = 0;
        const ZeroLength found =
            look_zero_length(self, guest_socket, native_fd, req->publish_from, err);
        if (found == ZeroLength::Blocked) return;
        (void)self.consume_pending_socket_io_locked(req->overlapped);
        ServedRecv& done = served.emplace_back();
        done.request = std::move(req);
        done.kind = found == ZeroLength::Ready ? ServedRecv::Kind::Ready
                                               : ServedRecv::Kind::Failed;
        done.err = err;
    }
}

// The receive that may take bytes next: on a stream only the oldest pending
// receive (a newer request must not steal bytes), on a datagram socket the
// oldest queued one.
std::shared_ptr<PendingRecvRequest> recv_head_locked(Ws2Manager& self,
                                                     u32 guest_socket) {
    auto qit = self.m_pending_recvs.find(guest_socket);
    if (qit == self.m_pending_recvs.end()) return {};
    const auto fit = self.m_stream_recv_fifo.find(guest_socket);
    const bool has_fifo =
        fit != self.m_stream_recv_fifo.end() && !fit->second.empty();
    for (const auto& req : qit->second) {
        if (req->zero_length) continue;
        if (!req->stream_ordered) return req;
        if (has_fifo && fit->second.front() == req->overlapped) return req;
    }
    return {};
}

// Take bytes off the socket for queued receives, head first, until the
// socket would block or no queued receive may read. Receiving under the lock
// is what makes it atomic with respect to CancelIoEx / closesocket, which
// complete a request by taking it out of the pending table under this lock:
// bytes are taken off the socket only for a request that is still pending,
// and once taken the request is ours to complete.
void serve_data_locked(Ws2Manager& self, u32 guest_socket, int native_fd,
                       std::deque<ServedRecv>& served) {
    for (;;) {
        std::shared_ptr<PendingRecvRequest> head =
            recv_head_locked(self, guest_socket);
        if (!head) return;
        // After shutdown(SD_RECEIVE) a pending receive stays pending
        // (ws2_ovres_probe shutdown_rd_under_recv); the host's SHUT_RD reads
        // as EOF and must not complete it.
        if (self.socket_state(guest_socket).shut_rd) return;
        ServedRecv& done = served.emplace_back();
        done.request = head;
        prepare_served_recv(done);
        const int flags = head->recv_flags | MSG_DONTWAIT;
        done.got = head->stream_ordered
                       ? ::recvmsg(native_fd, &done.msg, flags)
                       : ws2_recv_datagram(self, guest_socket, native_fd, &done.msg, flags);
        done.err = errno;
        if (done.got < 0 && (done.err == EAGAIN || done.err == EWOULDBLOCK)) {
            served.pop_back();
            return;
        }
        (void)self.consume_pending_socket_io_locked(head->overlapped);
    }
}

// True while a queued receive waits on readability: a zero-length one, or a
// data receive on a socket not shut down for receiving (those stay parked
// with no filter until closesocket or CancelIoEx completes them).
bool recvs_wait_on_read_locked(Ws2Manager& self, u32 guest_socket) {
    const auto queued = queued_recvs_locked(self, guest_socket);
    if (queued.empty()) return false;
    const bool parked = self.socket_state(guest_socket).shut_rd;
    return std::any_of(queued.begin(), queued.end(), [parked](const auto& req) {
        return req->zero_length || !parked;
    });
}

// The read filter could not be armed: every queued receive fails with the
// error, as a failed readiness wait does.
void fail_queued_recvs_locked(Ws2Manager& self, u32 guest_socket, int err,
                              std::deque<ServedRecv>& served) {
    for (auto& req : queued_recvs_locked(self, guest_socket)) {
        (void)self.consume_pending_socket_io_locked(req->overlapped);
        ServedRecv& done = served.emplace_back();
        done.request = std::move(req);
        done.kind = ServedRecv::Kind::Failed;
        done.err = err;
    }
}

void complete_served_recv(Ws2Manager& self, const ServedRecv& served) {
    const PendingRecvRequest& req = *served.request;
    switch (served.kind) {
    case ServedRecv::Kind::Ready:
        self.notify_overlapped_completion(
            static_cast<Handle>(req.guest_socket), 0, req.overlapped,
            req.is_64bit, STATUS_SUCCESS, 0, false, req.completion_routine,
            req.issuing_tid);
        return;
    case ServedRecv::Kind::Failed:
        self.notify_overlapped_completion(
            static_cast<Handle>(req.guest_socket), 0, req.overlapped, req.is_64bit,
            served.err == ECONNRESET && self.datagram_errors().tracked(req.guest_socket)
                ? STATUS_PORT_UNREACHABLE
                : 0xC0000001u,
            Ws2Manager::errno_to_wsa(served.err), false, req.completion_routine,
            req.issuing_tid);
        return;
    case ServedRecv::Kind::Received:
        pending_recv_complete(self, req, served.buf.data(), served.from,
                              served.msg, served.got, served.err);
        return;
    }
}
}  // namespace

bool Ws2Manager::begin_overlapped_recv(
    u32 guest_socket, int native_fd,
    std::vector<std::pair<GuestAddr, u32>> guest_bufs,
    int recv_flags, GuestAddr overlapped, bool is_64bit,
    GuestAddr bytes_recvd_ptr, Marshaler& m,
    GuestAddr from_ptr, GuestAddr fromlen_ptr,
    GuestAddr control_ptr, u32 control_capacity,
    GuestAddr control_len_ptr, GuestAddr msg_flags_ptr,
    GuestAddr completion_routine, u32 issuing_tid,
    bool* completed_immediately, bool write_pending_status) {
    if (completed_immediately) *completed_immediately = false;
    GuestMemory* memory = m_memory ? m_memory : &m.memory();
    if (!memory || overlapped == 0) {
        set_last_error(WSAEINVAL);
        return false;
    }

    if (write_pending_status &&
        !write_pending_status_block(*this, memory, overlapped, is_64bit)) {
        return false;
    }

    const size_t total_len = total_guest_buffer_length(guest_bufs);

    const FromPublisher publish_from{memory, from_ptr, fromlen_ptr};

    if (total_len == 0) {
        return begin_zero_length_recv(*this, m, guest_socket, native_fd,
                                      overlapped, is_64bit, bytes_recvd_ptr,
                                      completion_routine, issuing_tid,
                                      publish_from, completed_immediately);
    }

    const int host_family = host_socket_family(native_fd);
    const u32 recv_ctl_mask = socket_state(guest_socket).recv_ctl;
    const ControlPublisher publish_control{
        memory, control_ptr, control_capacity, control_len_ptr,
        msg_flags_ptr, is_64bit, recv_ctl_mask, host_family};

    int host_type = 0;
    socklen_t tl = sizeof(host_type);
    (void)::getsockopt(native_fd, SOL_SOCKET, SO_TYPE, &host_type, &tl);
    const bool stream_ordered = (host_type == SOCK_STREAM);

    std::vector<char> host(total_len ? total_len : 1);
    std::vector<struct iovec> iov(guest_bufs.size());
    {
        size_t off = 0;
        for (size_t i = 0; i < guest_bufs.size(); ++i) {
            iov[i].iov_base = host.data() + off;
            iov[i].iov_len = guest_bufs[i].second;
            off += guest_bufs[i].second;
        }
    }
    struct sockaddr_storage probe_ss{};
    std::vector<char> probe_control(control_len_ptr != 0 ? 512u : 0u);
    struct msghdr msg = {};
    msg.msg_iov = iov.data();
    msg.msg_iovlen = static_cast<int>(iov.size());
    if (from_ptr != 0) {
        msg.msg_name = &probe_ss;
        msg.msg_namelen = sizeof(probe_ss);
    }
    if (!probe_control.empty()) {
        msg.msg_control = probe_control.data();
        msg.msg_controllen = probe_control.size();
    }

    // Stream: enqueue before any recv so earlier pending ops stay ahead.
    {
        std::lock_guard<std::mutex> lock(m_overlapped_socket_io_mutex);
        track_pending_socket_io(guest_socket, overlapped, issuing_tid,
                                completion_routine, is_64bit);
        if (stream_ordered) {
            enqueue_stream_recv(guest_socket, overlapped);
        }
    }

    // Stream with an earlier pending recv must not steal bytes -- skip probe.
    bool skip_probe = false;
    if (stream_ordered) {
        std::lock_guard<std::mutex> lock(m_overlapped_socket_io_mutex);
        skip_probe = !is_stream_recv_head(guest_socket, overlapped);
    }

    ssize_t rc = -1;
    int recv_errno = EAGAIN;
    if (!skip_probe) {
        const IoPendingScope in_socket_request;  // GetThreadIOPendingFlag: may block
        // MSG_DONTWAIT, not O_NONBLOCK: that belongs to every thread that uses
        // the socket.
        const int probe_flags = recv_flags | MSG_DONTWAIT;
        rc = stream_ordered
                 ? ::recvmsg(native_fd, &msg, probe_flags)
                 : ws2_recv_datagram(*this, guest_socket, native_fd, &msg, probe_flags);
        recv_errno = errno;
    }
    // A stream head that completed here lets the next queued receive read.
    if (rc >= 0) {
        const bool accepted = complete_immediate_recv(
            *this, m, memory, guest_socket, overlapped, is_64bit, guest_bufs,
            host.data(), rc, publish_from, publish_control, probe_ss, msg,
            stream_ordered, bytes_recvd_ptr, completion_routine, issuing_tid,
            completed_immediately);
        wake_socket_io(guest_socket);
        return accepted;
    }

    if (!skip_probe && recv_errno != EAGAIN && recv_errno != EWOULDBLOCK) {
        // ov_from_with_error: the address is there, the count is not.
        if (!stream_ordered && recv_errno == ECONNRESET) publish_from(probe_ss);
        const bool accepted = fail_immediate_recv(*this, guest_socket,
                                                  overlapped, rc, recv_errno);
        wake_socket_io(guest_socket);
        return accepted;
    }

    // Pending: Learn leaves *lpNumberOfBytesRecvd alone.
    if (!queue_pending_recv(
            *this, std::make_shared<PendingRecvRequest>(PendingRecvRequest{
                       guest_socket, native_fd, overlapped, is_64bit, recv_flags,
                       memory, std::move(guest_bufs), total_len, publish_from,
                       publish_control, from_ptr, control_len_ptr,
                       completion_routine, issuing_tid, stream_ordered,
                       /*zero_length=*/false}))) {
        return false;
    }
    ipc::ipc_log(
        "WSARecv socket=0x%x ov=0x%llx total=%zu -> IO_PENDING (wait)",
        guest_socket, static_cast<unsigned long long>(overlapped), total_len);
    set_last_error(WSA_IO_PENDING);
    return true;
}

bool Ws2Manager::serve_pending_recvs_locked(u32 guest_socket, int native_fd,
                                            SocketIoCompletions& done) {
    if (!m_pending_recvs.contains(guest_socket)) return false;
    auto served = std::make_shared<std::deque<ServedRecv>>();
    drop_stale_recvs_locked(*this, guest_socket, native_fd);
    serve_zero_length_locked(*this, guest_socket, native_fd, *served);
    serve_data_locked(*this, guest_socket, native_fd, *served);
    // In serve order: a socket's receives complete in the order they took
    // their bytes.
    if (!served->empty()) {
        done.emplace_back([this, served] {
            for (const ServedRecv& recv : *served) complete_served_recv(*this, recv);
        });
    }
    return recvs_wait_on_read_locked(*this, guest_socket);
}

void Ws2Manager::fail_pending_recvs_locked(u32 guest_socket, int err,
                                           SocketIoCompletions& done) {
    auto served = std::make_shared<std::deque<ServedRecv>>();
    fail_queued_recvs_locked(*this, guest_socket, err, *served);
    if (served->empty()) return;
    done.emplace_back([this, served] {
        for (const ServedRecv& recv : *served) complete_served_recv(*this, recv);
    });
}

} // namespace vitreo::winapi::ws2_32
