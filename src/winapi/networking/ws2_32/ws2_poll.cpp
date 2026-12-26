// SPDX-License-Identifier: LGPL-2.1-only

/// @file ws2_poll.cpp
/// @brief WSAPoll.
///
/// Every rule below was measured on Windows for x86 and x64
/// (tools/oracle_probe/ws2_poll_probe.c, .expected); the names in the comments
/// are that probe's lines. The host's poll() differs in more than the bit
/// values: it reports a socket whose own side was shut down as hung up, it
/// says nothing about a peer's FIN to a caller that only asks to write, and it
/// returns for states Winsock does not report at all, and it never shows
/// urgent data. So the host's answer only says WHICH sockets to look at;
/// windows_revents() decides what the guest is told.

#include "winapi/networking/ws2_32/ws2_32.hpp"
#include "winapi/networking/ws2_32/ws2_32_internal.hpp"
#include "winapi/networking/ws2_32/ws2_socket_waiters.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <optional>
#include <unordered_map>
#include <vector>

#include <poll.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace vitreo::winapi::inline ws2_32 {

namespace {

// WSAPOLLFD event bits (winsock2.h): not the POSIX values they resemble.
constexpr u16 kPollErr = 0x0001;
constexpr u16 kPollHup = 0x0002;
constexpr u16 kPollNval = 0x0004;
constexpr u16 kPollWrNorm = 0x0010;
constexpr u16 kPollRdNorm = 0x0100;
constexpr u16 kPollRdBand = 0x0200;
/// Everything a caller may ask for; any other bit is WSAEINVAL (ev_*).
constexpr u16 kPollRequestable = kPollWrNorm | kPollRdNorm | kPollRdBand;

/// How long a socket in a state the host reports and Winsock does not (own
/// SD_RECEIVE, unread data for a caller that did not ask to read) is left out
/// of the poll set, so that the wait neither spins nor misses its next change.
constexpr int kQuietStepMs = 10;

/// One distinct socket of the array.
struct PolledSocket {
    u32 guest = 0;
    int fd = -1;
    u16 wanted = 0;        ///< all entries' events together
    bool stream = false;
    bool listening = false;
    short native = 0;      ///< the host's last answer
    bool writable = false; ///< set by windows_revents
    bool quiet = false;    ///< the host reports it, Winsock does not
    bool urgent = false;   ///< urgent data waits (UrgentWatch)

    [[nodiscard]] bool wants_urgent() const {
        return stream && !listening && (wanted & kPollRdBand) != 0;
    }
};

struct Entry {
    GuestAddr revents_at = 0;
    u16 events = 0;
    i32 socket = -1;  ///< index of its PolledSocket; -1 for no socket
};

/// Room to send, whatever the read side says: poll() leaves POLLOUT out of an
/// answer that has POLLHUP.
bool can_send(int fd) {
    pollfd probe{fd, POLLOUT, 0};
    return ::poll(&probe, 1, 0) > 0 && (probe.revents & (POLLOUT | POLLHUP)) != 0;
}

bool has_unread_data(int fd) {
    int available = 0;
    return ::ioctl(fd, FIONREAD, &available) == 0 && available > 0;
}

/// Everything Winsock would report for the socket now, wanted or not.
/// Entries take their events plus POLLERR and POLLHUP from it.
u16 windows_revents(Ws2Manager& mgr, PolledSocket& s) {
    s.writable = (s.native & POLLOUT) != 0;
    if (s.listening) {
        return (s.native & POLLIN) != 0 ? kPollRdNorm : u16{0};  // listen_pending
    }
    if ((s.native & POLLHUP) != 0) s.writable = can_send(s.fd);
    const auto state = mgr.socket_state(s.guest);
    if (!s.stream) {
        // A datagram socket has no peer to hang up (udp_shut_rd: writable
        // only). An empty datagram is data (udp_empty_datagram).
        u16 out = s.writable ? kPollWrNorm : u16{0};
        if ((s.native & POLLIN) != 0 && !state.shut_rd) out |= kPollRdNorm;
        return out;
    }
    if (state.connect_error != 0 || state.connect_in_progress) {
        bool still_pending = false;
        const u32 error = mgr.latch_connect_error(s.guest, s.fd, &still_pending);
        if (error != 0) {
            // connect_refused: the failure is reported with POLLWRNORM, and a
            // caller that did not ask for that hears nothing at all.
            if ((s.wanted & kPollWrNorm) == 0) return 0;
            s.writable = true;
            return kPollWrNorm | kPollHup | kPollErr;
        }
        if (still_pending || !s.writable) return 0;
        mgr.update_socket_state(s.guest, [](Ws2Manager::SocketState& st) {
            st.connect_in_progress = false;
            st.was_connected = true;
        });
    }
    if (state.aborted) {
        s.writable = true;
        return kPollWrNorm | kPollHup | kPollErr;  // own_shut_rd_unread
    }
    u16 out = 0;
    if ((s.native & (POLLIN | POLLHUP | POLLERR)) != 0) {
        switch (ws2_peer_close(s.fd)) {
        case PeerClose::Open:
            break;
        case PeerClose::Graceful:
            // Told apart only while the error waits: a later read of the same
            // closed connection looks like an orderly end (reset_after_recv).
            out |= state.peer_reset ? kPollHup | kPollErr : kPollHup;
            break;
        case PeerClose::Reset:
            // The reset drops what was unread (reset_unread).
            s.writable = true;
            return kPollWrNorm | kPollHup | kPollErr;
        }
        if (!state.shut_rd && has_unread_data(s.fd)) out |= kPollRdNorm;
    }
    // Urgent data alone is not normal data (oob_rw, oob_pollin).
    if (s.urgent) out |= kPollRdBand;
    if (s.writable) out |= kPollWrNorm;
    return out;
}

/// What the host has to watch for `s`. A stream is always watched for reading:
/// a peer's FIN is reported to every caller (fin_events_0, fin_w_only).
short native_events(const PolledSocket& s) {
    short events = 0;
    if ((s.wanted & kPollWrNorm) != 0 && !(s.quiet && s.writable)) events |= POLLOUT;
    if (s.quiet) return events;
    if (s.stream || (s.wanted & kPollRdNorm) != 0) events |= POLLIN;
    return events;
}

/// Finds urgent data, and is a descriptor to wait on for it. Darwin's poll()
/// leaves POLLPRI clear for urgent data, and MSG_OOB | MSG_PEEK takes it away
/// from the later read; kqueue's EVFILT_EXCEPT does neither.
class UrgentWatch {
public:
    explicit UrgentWatch(const std::vector<PolledSocket>& sockets) {
        std::vector<struct kevent> changes;
        for (usize i = 0; i < sockets.size(); ++i) {
            if (!sockets[i].wants_urgent()) continue;
            // EV_CLEAR: what was collected once does not wake the wait again.
            EV_SET(&changes.emplace_back(), static_cast<uintptr_t>(sockets[i].fd),
                   EVFILT_EXCEPT, EV_ADD | EV_CLEAR, NOTE_OOB, 0,
                   reinterpret_cast<void*>(i));
        }
        if (changes.empty()) return;
        m_queue = ::kqueue();
        if (m_queue < 0) return;
        for (struct kevent& change : changes) {
            // One at a time: a socket closed just now must not keep the
            // others from being watched.
            (void)::kevent(m_queue, &change, 1, nullptr, 0, nullptr);
        }
    }
    ~UrgentWatch() {
        if (m_queue >= 0) ::close(m_queue);
    }
    UrgentWatch(const UrgentWatch&) = delete;
    UrgentWatch& operator=(const UrgentWatch&) = delete;

    /// -1 when no socket needs it.
    [[nodiscard]] int fd() const { return m_queue; }
    /// Mark the sockets on which urgent data has arrived.
    void collect(std::vector<PolledSocket>& sockets) {
        if (m_queue < 0) return;
        struct kevent events[16];
        const struct timespec now{0, 0};
        int count = 0;
        do {
            count = ::kevent(m_queue, nullptr, 0, events, 16, &now);
            for (int i = 0; i < count; ++i) {
                if ((events[i].fflags & NOTE_OOB) == 0) continue;
                sockets[reinterpret_cast<usize>(events[i].udata)].urgent = true;
            }
        } while (count == 16);
    }

private:
    int m_queue = -1;
};

} // namespace

void ws2::impl_WSAPoll(Marshaler& m, Ws2Manager& mgr) {
    if (!require_winsock(mgr, m, Ws2NotInitReturn::SocketError)) return;

    // int WSAPoll(LPWSAPOLLFD fdArray, ULONG fds, INT timeout)
    // WSAPOLLFD { SOCKET fd; SHORT events; SHORT revents; }: SOCKET is
    // UINT_PTR, so an entry is 8 bytes on x86 and 16 on x64 (layout).
    const GuestAddr array = m.arg_ptr(0);
    const u32 count = m.arg32(1);
    const i32 timeout_ms = static_cast<i32>(m.arg32(2));
    const bool is64 = m.cpu_is_64bit();
    const u32 stride = is64 ? 16 : 8;
    const u32 events_offset = is64 ? 8 : 4;
    const auto fail_with = [&](u32 error) {
        mgr.set_last_error(error);
        m.set_return(static_cast<u64>(SOCKET_ERROR_VAL));
    };
    if (count == 0) return fail_with(WSAEINVAL);  // fds_0, null_array_0
    if (!ws2_guest_range_ok(m, array, static_cast<u64>(count) * stride, /*write=*/true)) {
        return fail_with(WSAEFAULT);  // null_array, bad_array
    }

    std::vector<Entry> entries;
    entries.reserve(count);
    std::vector<PolledSocket> sockets;
    std::vector<u32> guests;
    std::unordered_map<u32, i32> index_of;
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr at = array + static_cast<GuestAddr>(i) * stride;
        const u64 handle = is64 ? m.read_u64(at).value_or(0) : m.read_u32(at).value_or(0);
        Entry entry{at + events_offset + 2, m.read_u16(at + events_offset).value_or(0), -1};
        const bool negative = is64 ? static_cast<i64>(handle) < 0
                                   : static_cast<i32>(static_cast<u32>(handle)) < 0;
        // A negative descriptor is an unused slot: its events do not count
        // (negative_bad_events). An unknown one is checked like any other.
        if (!negative && (entry.events & ~kPollRequestable) != 0) {
            // Entries behind this one stay untouched (invalid_bad_events).
            (void)m.write_u16(entry.revents_at, 0);
            return fail_with(WSAEINVAL);
        }
        const u32 guest = negative || (handle >> 32) != 0 ? 0 : static_cast<u32>(handle);
        const int fd = guest != 0 ? mgr.get_native_fd(guest) : -1;
        if (fd < 0) {
            (void)m.write_u16(entry.revents_at, kPollNval);
            entries.push_back(entry);
            continue;
        }
        (void)m.write_u16(entry.revents_at, 0);
        const auto [slot, added] = index_of.try_emplace(guest, static_cast<i32>(sockets.size()));
        if (added) {
            PolledSocket s;
            s.guest = guest;
            s.fd = fd;
            int type = 0;
            socklen_t type_len = sizeof(type);
            (void)::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_len);
            s.stream = type == SOCK_STREAM;
            s.listening = s.stream && mgr.is_listening(guest);
            sockets.push_back(s);
            guests.push_back(guest);
        }
        entry.socket = slot->second;
        sockets[static_cast<usize>(entry.socket)].wanted |= entry.events;
        entries.push_back(entry);
    }
    if (sockets.empty()) return fail_with(WSAENOTSOCK);  // negative_only, invalid_only

    using Clock = std::chrono::steady_clock;
    const bool forever = timeout_ms < 0;
    const auto deadline = Clock::now() + std::chrono::milliseconds(forever ? 0 : timeout_ms);
    const IoPendingScope in_socket_request;  // GetThreadIOPendingFlag: may block
    std::optional<SocketWaiters::Wait> wait;
    if (timeout_ms != 0) wait.emplace(mgr.socket_waiters(), guests);

    UrgentWatch urgent(sockets);

    // The sockets, then the two descriptors that show what poll() does not.
    std::vector<pollfd> native(sockets.size() + 2);
    pollfd& wait_slot = native[sockets.size()];
    pollfd& urgent_slot = native[sockets.size() + 1];
    std::vector<u16> revents(sockets.size());
    for (bool first = true;; first = false) {
        // The first look never waits: a state that poll() cannot show may
        // already be there.
        int step_ms = 0;
        bool last = timeout_ms == 0;
        if (!first) {
            step_ms = -1;
            if (!forever) {
                const auto left = std::chrono::ceil<std::chrono::milliseconds>(
                    deadline - Clock::now()).count();
                last = left <= 0;
                step_ms = static_cast<int>(std::max<i64>(left, 0));
            }
            const auto at_most = [&](int ms) {
                if (step_ms < 0 || step_ms > ms) {
                    step_ms = ms;
                    last = false;
                }
            };
            if (std::ranges::any_of(sockets, &PolledSocket::quiet)) at_most(kQuietStepMs);
            if (wait && wait->fd() < 0) at_most(SocketWaiters::kNoPipeStepMs);
        }
        for (usize i = 0; i < sockets.size(); ++i) {
            // A socket with nothing to watch still has to be listed: -1 is
            // skipped by the host.
            const short events = sockets[i].fd >= 0 ? native_events(sockets[i]) : short{0};
            native[i] = pollfd{events != 0 ? sockets[i].fd : -1, events, 0};
        }
        wait_slot = pollfd{wait ? wait->fd() : -1, POLLIN, 0};
        urgent_slot = pollfd{urgent.fd(), POLLIN, 0};
        const int rc = ::poll(native.data(), static_cast<nfds_t>(native.size()), step_ms);
        if (rc < 0 && errno != EINTR && errno != EAGAIN) {
            return fail_with(Ws2Manager::errno_to_wsa(errno));
        }
        if (rc > 0 && wait_slot.revents != 0) wait->clear();
        if (first || (rc > 0 && urgent_slot.revents != 0)) urgent.collect(sockets);

        // The result counts sockets, not entries: one that is listed twice and
        // ready in both counts once (same_twice_both, first_again).
        u32 ready = 0;
        for (usize i = 0; i < sockets.size(); ++i) {
            PolledSocket& s = sockets[i];
            const int fd = mgr.get_native_fd(s.guest);
            if (fd != s.fd) {
                s.fd = fd;
                s.quiet = false;
            }
            if (fd < 0) {
                revents[i] = kPollNval;  // closed_while_waiting
                ++ready;
                continue;
            }
            s.native = rc > 0 ? native[i].revents : short{0};
            if (!s.stream && (s.wanted & kPollRdNorm) != 0) {
                // ws2_udp_unreach_probe poll: the report of an undeliverable
                // datagram is read like one (0x110, no POLLERR).
                if (mgr.datagram_errors().pending(s.guest) != 0) {
                    s.native |= POLLIN;
                } else if ((s.native & POLLIN) != 0 &&
                           !ws2_datagram_readable(mgr, s.guest, s.fd)) {
                    s.native = static_cast<short>(s.native & ~POLLIN);
                }
            }
            revents[i] = s.native != 0 || s.urgent ? windows_revents(mgr, s) : u16{0};
            const u16 reported = revents[i] & (s.wanted | kPollErr | kPollHup | kPollNval);
            s.quiet = s.native != 0 && reported == 0;
            if (reported != 0) ++ready;
        }

        for (const Entry& entry : entries) {
            if (ready == 0) break;
            if (entry.socket < 0) continue;  // POLLNVAL is written, not counted
            const u16 value = revents[static_cast<usize>(entry.socket)] &
                              (entry.events | kPollErr | kPollHup | kPollNval);
            if (value != 0) (void)m.write_u16(entry.revents_at, value);
        }
        if (ready != 0 || last) {
            mgr.set_last_error(0);  // last_error_on_success
            m.set_return(ready);
            return;
        }
    }
}

} // namespace vitreo::winapi::ws2_32
