// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file begin_overlapped_send.cpp
/// @brief Ws2Manager::begin_overlapped_send, Ws2Manager::begin_overlapped_connect
/// and Ws2Manager::serve_pending_writes_locked
///
/// Microsoft Learn, WSASend: on an overlapped socket a send that cannot be
/// completed immediately returns SOCKET_ERROR with WSA_IO_PENDING, and the
/// operation finishes later by signalling the OVERLAPPED's hEvent (or posting
/// to the associated completion port). It does not return WSAEWOULDBLOCK --
/// that is the non-overlapped contract, and it tells the caller "nothing was
/// queued, do it yourself", which an overlapped caller is not written to do.
///
/// Vitreo used to fall through to WSAEWOULDBLOCK here, with a comment saying
/// there was no deferred-send worker yet. The visible cost: a content
/// downloader opens an HTTP/2 client, and its request send hits a full
/// socket buffer, so the fetch stalls until the caller gives up with a
/// connection timeout and the transfer never starts. Same shape as the
/// recorded WSARecv / WSARecvFrom overlapped fixes.
///
/// Pending sends and ConnectEx requests queue per socket in issue order; the
/// socket reactor serves the head of each queue when the socket is writable,
/// so the bytes of a stream go out in the order the sends were issued.

#include "winapi/system/ntdll/thread/thread.hpp"
#include "ws2_32.hpp"
#include "winapi/networking/ws2_32/ws2_32_internal.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/marshaler.hpp"
#include "ipc/ipc_gate.hpp"
#include "core/memory/guest_memory.hpp"

#include <poll.h>
#include <sys/socket.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <memory>
#include <utility>

namespace vitreo::winapi::inline ws2_32 {

namespace {
constexpr u32 kSendStatusPending = 0x00000103u;
constexpr u32 kSendStatusSuccess = 0x00000000u;
constexpr u32 kSendStatusUnsuccessful = 0xC0000001u;
// MS-ERREF: a refused transport connection is STATUS_CONNECTION_REFUSED,
// not STATUS_UNSUCCESSFUL (ws2_ovres_probe gor_refused internal=0xc0000236).
constexpr u32 kStatusConnectionRefused = 0xC0000236u;
}  // namespace

// Everything the reactor needs to finish a send or ConnectEx once the call
// has returned.
struct PendingWriteRequest {
    enum class Kind { Send, Connect };
    Kind kind;
    u32 guest_socket;
    int native_fd;
    GuestAddr overlapped;
    bool is_64bit;
    int send_flags;
    std::vector<char> data;
    usize sent = 0;
    // Send: bytes the call itself already put on the socket.
    u32 already_sent = 0;
    GuestAddr completion_routine = 0;
    u32 issuing_tid = 0;
    bool stream_ordered = false;
    // ConnectEx: the connect has not completed yet.
    bool connecting = false;
    GuestMemory* memory = nullptr;
    GuestAddr bytes_sent_ptr = 0;
};

GuestAddr pending_write_overlapped(const PendingWriteRequest& request) {
    return request.overlapped;
}

namespace {

// A request the reactor finished under the lock, completed once it is
// released.
struct ServedWrite {
    std::shared_ptr<PendingWriteRequest> request;
    u32 bytes = 0;
    u32 nt_status = kSendStatusSuccess;
    u32 win_error = 0;
};

void complete_served_send(Ws2Manager& self, const ServedWrite& served) {
    const PendingWriteRequest& req = *served.request;
    if (served.win_error != 0) {
        ipc::ipc_log("WSASend complete socket=0x%x ov=0x%llx error=%u",
                     req.guest_socket,
                     static_cast<unsigned long long>(req.overlapped),
                     served.win_error);
    } else {
        ipc::ipc_log("WSASend complete socket=0x%x ov=0x%llx bytes=%u",
                     req.guest_socket,
                     static_cast<unsigned long long>(req.overlapped),
                     served.bytes);
    }
    self.notify_overlapped_completion(
        static_cast<Handle>(req.guest_socket), served.bytes, req.overlapped,
        req.is_64bit, served.nt_status, served.win_error, false,
        req.completion_routine, req.issuing_tid);
}

void complete_served_connect(Ws2Manager& self, const ServedWrite& served) {
    const PendingWriteRequest& req = *served.request;
    const u32 nt_status = served.win_error == WSAECONNREFUSED
                              ? kStatusConnectionRefused
                              : served.nt_status;
    if (req.bytes_sent_ptr != 0 && req.memory) {
        (void)req.memory->write_u32(req.bytes_sent_ptr, served.bytes);
    }
    ipc::ipc_log("ConnectEx complete socket=0x%x ov=0x%llx bytes=%u error=%u",
                 req.guest_socket,
                 static_cast<unsigned long long>(req.overlapped), served.bytes,
                 served.win_error);
    // Learn WSAEventSelect: FD_WRITE is recorded when a socket is connected
    // with ConnectEx.
    if (served.win_error == 0) {
        self.update_socket_state(req.guest_socket, [](auto& state) { state.connect_context_pending = true; });
        self.note_stream_connected(req.guest_socket);
    }
    self.notify_overlapped_completion(
        static_cast<Handle>(req.guest_socket), served.bytes, req.overlapped,
        req.is_64bit, nt_status, served.win_error,
        /*completed_synchronously=*/false);
}

void complete_served_write(Ws2Manager& self, const ServedWrite& served) {
    if (served.request->kind == PendingWriteRequest::Kind::Connect) {
        complete_served_connect(self, served);
    } else {
        complete_served_send(self, served);
    }
}

void append_served_writes(Ws2Manager& self, std::vector<ServedWrite> served,
                          SocketIoCompletions& done) {
    if (served.empty()) return;
    done.emplace_back([&self, served = std::move(served)] {
        for (const ServedWrite& write : served) complete_served_write(self, write);
    });
}

ServedWrite failed_write(std::shared_ptr<PendingWriteRequest> request,
                         u32 win_error) {
    const u32 bytes = request->kind == PendingWriteRequest::Kind::Connect
                          ? static_cast<u32>(request->sent)
                          : 0u;
    return ServedWrite{std::move(request), bytes, kSendStatusUnsuccessful,
                       win_error};
}

std::vector<std::shared_ptr<PendingWriteRequest>> queued_writes_locked(
    Ws2Manager& self, u32 guest_socket) {
    auto qit = self.m_pending_writes.find(guest_socket);
    if (qit == self.m_pending_writes.end()) return {};
    return {qit->second.begin(), qit->second.end()};
}

// Drop the queued requests the reactor must not serve: one already completed
// (closesocket, CancelIoEx), one teardown cancelled without a completion, and
// one whose socket no longer owns the host fd it was issued on -- never I/O
// on a stale fd; that one completes aborted.
void drop_stale_writes_locked(Ws2Manager& self, u32 guest_socket,
                              int native_fd, std::vector<ServedWrite>& served) {
    for (auto& req : queued_writes_locked(self, guest_socket)) {
        const auto it = self.m_pending_socket_io.find(req->overlapped);
        if (it == self.m_pending_socket_io.end()) {
            auto& queue = self.m_pending_writes[guest_socket];
            std::erase(queue, req);
            if (queue.empty()) self.m_pending_writes.erase(guest_socket);
            continue;
        }
        if (it->second.cancel) {
            (void)self.consume_pending_socket_io_locked(req->overlapped);
            continue;
        }
        if (req->native_fd == native_fd) continue;
        (void)self.consume_pending_socket_io_locked(req->overlapped);
        served.push_back(ServedWrite{std::move(req), 0, STATUS_CANCELLED,
                                     WSA_OPERATION_ABORTED});
    }
}

enum class WriteStep { Blocked, Finished };

// ConnectEx: the connect completes when the socket turns writable, with the
// error SO_ERROR reports (a hang-up or error without one is a refusal).
WriteStep advance_connect_locked(PendingWriteRequest& req, u32& win_error) {
    struct pollfd pfd{};
    pfd.fd = req.native_fd;
    pfd.events = POLLOUT | POLLERR | POLLHUP;
    int pr = 0;
    do {
        pr = ::poll(&pfd, 1, 0);
    } while (pr < 0 && errno == EINTR);
    if (pr < 0) {
        win_error = Ws2Manager::errno_to_wsa(errno);
        return WriteStep::Finished;
    }
    if (pr == 0) return WriteStep::Blocked;
    int socket_error = 0;
    socklen_t error_length = sizeof(socket_error);
    if (::getsockopt(req.native_fd, SOL_SOCKET, SO_ERROR, &socket_error,
                     &error_length) != 0) {
        socket_error = errno;
    }
    if (socket_error != 0 || (pfd.revents & (POLLERR | POLLHUP))) {
        if (socket_error == 0) socket_error = ECONNREFUSED;
        win_error = Ws2Manager::errno_to_wsa(socket_error);
        return WriteStep::Finished;
    }
    req.connecting = false;
    return WriteStep::Blocked;
}

// Put the request's bytes on the socket until they are all sent, the socket
// would block, or the send fails. The reactor must never block, whatever
// mode the guest left the socket in.
WriteStep advance_send_locked(Ws2Manager& self, PendingWriteRequest& req, u32& win_error) {
    while (req.sent < req.data.size()) {
        const ssize_t n = ws2_host_send(self, req.guest_socket, req.native_fd,
                                        req.data.data() + req.sent,
                                        req.data.size() - req.sent,
                                        req.send_flags | MSG_DONTWAIT);
        if (n > 0) {
            req.sent += static_cast<usize>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return WriteStep::Blocked;
        }
        if (n == 0 && req.kind == PendingWriteRequest::Kind::Send) {
            return WriteStep::Blocked;
        }
        win_error = Ws2Manager::errno_to_wsa(n < 0 ? errno : ECONNRESET);
        return WriteStep::Finished;
    }
    return WriteStep::Finished;
}

WriteStep advance_write_locked(Ws2Manager& self, PendingWriteRequest& req, u32& win_error) {
    if (req.connecting) {
        const WriteStep step = advance_connect_locked(req, win_error);
        if (step == WriteStep::Finished || req.connecting) return step;
    }
    return advance_send_locked(self, req, win_error);
}

ServedWrite finished_write(std::shared_ptr<PendingWriteRequest> request,
                           u32 win_error) {
    if (win_error != 0) return failed_write(std::move(request), win_error);
    const u32 bytes =
        request->kind == PendingWriteRequest::Kind::Connect
            ? static_cast<u32>(request->sent)
            : request->already_sent + static_cast<u32>(request->data.size());
    return ServedWrite{std::move(request), bytes, kSendStatusSuccess, 0};
}

// Hand a pending send or ConnectEx to the reactor. False (last error set)
// when the reactor cannot run.
bool queue_pending_write(Ws2Manager& self,
                         std::shared_ptr<PendingWriteRequest> request,
                         const char* api) {
    const u32 guest_socket = request->guest_socket;
    const GuestAddr overlapped = request->overlapped;
    int err = 0;
    {
        std::lock_guard<std::mutex> lock(self.m_overlapped_socket_io_mutex);
        self.track_pending_socket_io(guest_socket, overlapped,
                                     request->issuing_tid,
                                     request->completion_routine,
                                     request->is_64bit);
        self.m_pending_writes[guest_socket].push_back(std::move(request));
        err = self.wake_socket_io_locked(guest_socket);
        if (err != 0) (void)self.consume_pending_socket_io_locked(overlapped);
    }
    if (err == 0) return true;
    static std::atomic<bool> once{false};
    if (!once.exchange(true)) {
        std::fprintf(stderr,
                     "[vitreo] ws2_32!%s: socket reactor unavailable "
                     "(errno=%d); overlapped sends and connects that would "
                     "pend fail\n",
                     api, err);
    }
    self.set_last_error(Ws2Manager::errno_to_wsa(err));
    return false;
}

}  // namespace

bool Ws2Manager::begin_overlapped_send(
    u32 guest_socket, int native_fd, std::vector<char> remaining,
    u32 already_sent, int send_flags, GuestAddr overlapped, bool is_64bit,
    GuestAddr bytes_sent_ptr, Marshaler& m,
    GuestAddr completion_routine, u32 issuing_tid) {
    GuestMemory* memory = m_memory ? m_memory : &m.memory();
    if (!memory || overlapped == 0) {
        set_last_error(WSAEINVAL);
        return false;
    }

    // Windows leaves lpNumberOfBytesSent alone for a pending overlapped send;
    // the real count arrives with the completion.
    const auto pending_write = is_64bit
        ? memory->write_u64(overlapped, kSendStatusPending)
        : memory->write_u32(overlapped, kSendStatusPending);
    const auto count_write = is_64bit
        ? memory->write_u64(overlapped + 8, 0)
        : memory->write_u32(overlapped + 4, 0);
    if (pending_write.is_err() || count_write.is_err()) {
        set_last_error(WSAEFAULT);
        return false;
    }

    int host_type = 0;
    socklen_t type_length = sizeof(host_type);
    (void)::getsockopt(native_fd, SOL_SOCKET, SO_TYPE, &host_type, &type_length);
    auto request = std::make_shared<PendingWriteRequest>(PendingWriteRequest{
        PendingWriteRequest::Kind::Send, guest_socket, native_fd, overlapped,
        is_64bit, send_flags, std::move(remaining), 0, already_sent,
        completion_routine, issuing_tid,
        /*stream_ordered=*/host_type == SOCK_STREAM});
    if (!queue_pending_write(*this, std::move(request), "WSASend")) return false;
    ipc::ipc_log("WSASend socket=0x%x ov=0x%llx -> IO_PENDING (%zu deferred)",
                 guest_socket, static_cast<unsigned long long>(overlapped),
                 static_cast<usize>(0));
    set_last_error(WSA_IO_PENDING);
    return true;
}

bool Ws2Manager::begin_overlapped_connect(
    u32 guest_socket, int native_fd, GuestAddr overlapped, bool is_64bit,
    GuestMemory* memory, GuestAddr bytes_sent_ptr, bool connecting,
    std::vector<Byte> initial_data) {
    auto request = std::make_shared<PendingWriteRequest>(PendingWriteRequest{
        PendingWriteRequest::Kind::Connect, guest_socket, native_fd, overlapped,
        is_64bit, 0,
        std::vector<char>(initial_data.begin(), initial_data.end()), 0, 0, 0,
        // The issuer: CancelIo's own-thread filter and GetThreadIOPendingFlag.
        ThreadManager::get_current_thread_id_static(),
        /*stream_ordered=*/true, connecting, memory, bytes_sent_ptr});
    return queue_pending_write(*this, std::move(request), "ConnectEx");
}

bool Ws2Manager::stream_sends_queued(u32 guest_socket) {
    std::lock_guard<std::mutex> lock(m_overlapped_socket_io_mutex);
    const auto qit = m_pending_writes.find(guest_socket);
    if (qit == m_pending_writes.end()) return false;
    return std::any_of(qit->second.begin(), qit->second.end(),
                       [](const auto& req) {
                           return req->stream_ordered && !req->connecting;
                       });
}

bool Ws2Manager::serve_pending_writes_locked(u32 guest_socket, int native_fd,
                                             SocketIoCompletions& done) {
    if (!m_pending_writes.contains(guest_socket)) return false;
    std::vector<ServedWrite> served;
    drop_stale_writes_locked(*this, guest_socket, native_fd, served);
    // Head first: a later request touches the socket only once every earlier
    // one has finished.
    for (;;) {
        const auto qit = m_pending_writes.find(guest_socket);
        if (qit == m_pending_writes.end()) break;
        std::shared_ptr<PendingWriteRequest> head = qit->second.front();
        u32 win_error = 0;
        if (advance_write_locked(*this, *head, win_error) == WriteStep::Blocked) break;
        (void)consume_pending_socket_io_locked(head->overlapped);
        served.push_back(finished_write(std::move(head), win_error));
    }
    append_served_writes(*this, std::move(served), done);
    return m_pending_writes.contains(guest_socket);
}

void Ws2Manager::fail_pending_writes_locked(u32 guest_socket, int err,
                                            SocketIoCompletions& done) {
    std::vector<ServedWrite> served;
    for (auto& req : queued_writes_locked(*this, guest_socket)) {
        (void)consume_pending_socket_io_locked(req->overlapped);
        served.push_back(failed_write(std::move(req), errno_to_wsa(err)));
    }
    append_served_writes(*this, std::move(served), done);
}

} // namespace vitreo::winapi::ws2_32
