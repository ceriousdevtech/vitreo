/// @file test_ws2_32_datagram_errors.cpp
/// @brief What a UDP socket reports when a datagram it sent found no one,
///        pinned to tools/oracle_probe/ws2_udp_unreach_probe.expected (x64)
///        and .x86.expected (x86, the same lines). The comments name the
///        probe's lines; each test runs over IPv4 and IPv6 loopback.

#include "ws2_datagram_fixture.hpp"

using namespace vitreo;
using namespace vitreo::winapi;

namespace vitreo::winapi::ws2_contract_test {

class Ws2DatagramErrorTest : public Ws2DatagramTest {};

// send_dead, fionread, so_error, peek, after_peek, then
TEST_P(Ws2DatagramErrorTest, ReceiveReportsTheUnreachableAddress) {
    both_families([&] {
        const u64 s = dgram();
        const u16 dead = dead_port();
        undeliverable(s, dead);
        EXPECT_EQ(fionread(s), 1u);
        (void)mem_.write_u32(kFlags, 0xCCCC);
        (void)mem_.write_u32(kCount, 4);
        EXPECT_EQ(call("getsockopt", {s, 0xFFFF, 0x1007, kFlags, kCount}), 0u);
        EXPECT_EQ(mem_.read_u32(kFlags).value(), 0u);
        for (const u32 flags : {2u /* MSG_PEEK */, 0u}) {
            SCOPED_TRACE(flags);
            EXPECT_EQ(recvfrom(s, flags), kFailed);
            EXPECT_EQ(wsa_error(), kReset);
            expect_from(dead);
            EXPECT_EQ(mem_.read_u8(kBuf).value(), 0xCC);  // buf_touched=0
        }
        EXPECT_EQ(recvfrom(s), kFailed);
        EXPECT_EQ(wsa_error(), kWouldBlock);
        EXPECT_EQ(mem_.read_u32(kFromLen).value(), 128u);
        (void)call("closesocket", {s});
    });
}

// three_sends, send_with_error, recv, wsarecv, wsarecvfrom
TEST_P(Ws2DatagramErrorTest, EveryDatagramHasItsReport) {
    both_families([&] {
        const u64 s = dgram();
        const u16 dead = dead_port();
        for (int i = 0; i < 3; ++i) undeliverable(s, dead);  // sends go on working
        expect_recv_error("recv", s, kReset);
        wsabuf(64);
        EXPECT_EQ(wsarecv(s), kFailed);
        EXPECT_EQ(wsa_error(), kReset);
        EXPECT_EQ(count(), 57005u);
        EXPECT_EQ(mem_.read_u32(kFlags).value(), 0u);
        EXPECT_EQ(wsarecvfrom(s), kFailed);
        EXPECT_EQ(wsa_error(), kReset);
        EXPECT_EQ(count(), 57005u);
        expect_from(dead);
        expect_recv_error("last", s, kWouldBlock);
        (void)call("closesocket", {s});
    });
}

// order_1 .. order_4, fionread_data .. fionread_none
TEST_P(Ws2DatagramErrorTest, ReportsKeepTheirPlaceBetweenDatagrams) {
    both_families([&] {
        const u64 s = dgram(), other = dgram();
        const u16 port = local_port(s), dead = dead_port();
        const auto queued = [&](u32 n) {
            return eventually([&] {
                int have = 0;
                socklen_t length = sizeof(have);
                (void)::getsockopt(mgr_.get_native_fd(static_cast<u32>(s)), SOL_SOCKET,
                                   SO_NUMRCVPKT, &have, &length);
                return have == static_cast<int>(n);
            });
        };
        ASSERT_EQ(send_to(other, port, 7), 7u);
        ASSERT_TRUE(queued(1));
        EXPECT_EQ(fionread(s), 7u);
        undeliverable(s, dead);
        EXPECT_EQ(fionread(s), 7u);
        ASSERT_EQ(send_to(other, port, 9), 9u);
        ASSERT_TRUE(queued(2));
        EXPECT_EQ(fionread(s), 16u);
        EXPECT_EQ(recvfrom(s), 7u);
        expect_from(local_port(other));
        EXPECT_EQ(recvfrom(s), kFailed);
        EXPECT_EQ(wsa_error(), kReset);
        expect_from(dead);
        EXPECT_EQ(fionread(s), 9u);
        EXPECT_EQ(recvfrom(s), 9u);
        EXPECT_EQ(fionread(s), 0u);
        EXPECT_EQ(recvfrom(s), kFailed);
        EXPECT_EQ(wsa_error(), kWouldBlock);
        ASSERT_EQ(send_to(other, port, 0), 0u);
        ASSERT_TRUE(queued(1));
        EXPECT_EQ(fionread(s), 1u);  // fionread_empty
        ASSERT_EQ(send_to(other, port, 5), 5u);
        ASSERT_TRUE(queued(2));
        EXPECT_EQ(fionread(s), 5u);  // fionread_empty_5
        (void)call("closesocket", {s});
        (void)call("closesocket", {other});
    });
}

// select_after, select_sets, poll, blocked_select_wakes
TEST_P(Ws2DatagramErrorTest, SelectAndPollFindTheReport) {
    both_families([&] {
        const u64 s = dgram();
        const u16 dead = dead_port();
        const GuestAddr timeout = kSet + 0x300;
        const auto select = [&](u32 seconds) {
            for (const GuestAddr set : {kSet, kSet + 0x100, kSet + 0x200}) {
                (void)mem_.write_u32(set, 1);
                put_ptr(set + (is64() ? 8 : 4), s);
            }
            (void)mem_.write_u32(timeout, seconds);
            (void)mem_.write_u32(timeout + 4, 0);
            const bool all = seconds == 0;
            return rc32(call("select", {0, kSet, all ? kSet + 0x100 : 0,
                                        all ? kSet + 0x200 : 0, timeout}));
        };
        undeliverable(s, dead);
        EXPECT_EQ(select(0), 2u);
        EXPECT_EQ(mem_.read_u32(kSet).value(), 1u);
        EXPECT_EQ(mem_.read_u32(kSet + 0x100).value(), 1u);
        EXPECT_EQ(mem_.read_u32(kSet + 0x200).value(), 0u);
        put_ptr(kSet, s);
        (void)mem_.write_u16(kSet + (is64() ? 8 : 4), 0x0110);
        EXPECT_EQ(rc32(call("WSAPoll", {kSet, 1, 0})), 1u);
        EXPECT_EQ(mem_.read_u16(kSet + (is64() ? 10 : 6)).value(), 0x0110);
        expect_recv_error("then", s, kReset);
        for (const bool poll : {false, true}) {
            SCOPED_TRACE(poll ? "WSAPoll" : "select");
            const auto started = std::chrono::steady_clock::now();
            const int fd = mgr_.get_native_fd(static_cast<u32>(s));
            sockaddr_storage peer{};
            const socklen_t peer_len = host_loopback(peer, dead);
            std::thread sender([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                answer_again();
                (void)::sendto(fd, "x", 1, 0, reinterpret_cast<sockaddr*>(&peer), peer_len);
            });
            if (poll) {
                put_ptr(kSet, s);
                (void)mem_.write_u16(kSet + (is64() ? 8 : 4), 0x0100);
                EXPECT_EQ(rc32(call("WSAPoll", {kSet, 1, 5000})), 1u);
                EXPECT_EQ(mem_.read_u16(kSet + (is64() ? 10 : 6)).value(), 0x0100);
            } else {
                EXPECT_EQ(select(5), 1u);
            }
            EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(2));
            sender.join();
            expect_recv_error("after the wait", s, kReset);
        }
        (void)call("closesocket", {s});
    });
}

// blocked_recv_wakes; and SO_RCVTIMEO still ends the receive (WSAETIMEDOUT)
TEST_P(Ws2DatagramErrorTest, BlockedReceiveEnds) {
    both_families([&] {
        const u64 s = dgram(/*nonblocking=*/false);
        const u16 dead = dead_port();
        (void)mem_.write_u32(kFlags, 100);
        ASSERT_EQ(call("setsockopt", {s, 0xFFFF, 0x1006, kFlags, 4}), 0u);
        auto started = std::chrono::steady_clock::now();
        expect_recv_error("timeout", s, 10060);
        EXPECT_GE(std::chrono::steady_clock::now() - started, std::chrono::milliseconds(95));
        (void)mem_.write_u32(kFlags, 0);
        ASSERT_EQ(call("setsockopt", {s, 0xFFFF, 0x1006, kFlags, 4}), 0u);
        mgr_.datagram_errors().before_send(static_cast<u32>(s));
        const int fd = mgr_.get_native_fd(static_cast<u32>(s));
        sockaddr_storage peer{};
        const socklen_t peer_len = host_loopback(peer, dead);
        std::thread sender([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            answer_again();
            (void)::sendto(fd, "x", 1, 0, reinterpret_cast<sockaddr*>(&peer), peer_len);
        });
        expect_recv_error("blocked_recv_wakes", s, kReset);
        sender.join();
        (void)call("closesocket", {s});
    });
}

// A blocking receive still gets data that arrives while it waits.
TEST_P(Ws2DatagramErrorTest, BlockedReceiveGetsData) {
    both_families([&] {
        const u64 s = dgram(/*nonblocking=*/false), other = dgram();
        sockaddr_storage peer{};
        const socklen_t peer_len = host_loopback(peer, local_port(s));
        const int fd = mgr_.get_native_fd(static_cast<u32>(other));
        std::thread sender([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            (void)::sendto(fd, "abcde", 5, 0, reinterpret_cast<sockaddr*>(&peer), peer_len);
        });
        EXPECT_EQ(recvfrom(s), 5u);
        expect_from(local_port(other));
        sender.join();
        (void)call("closesocket", {s});
        (void)call("closesocket", {other});
    });
}

// event_wait, event_enum, event_recv, event_wait_again
TEST_P(Ws2DatagramErrorTest, NetworkEventIsFdReadWithoutAnError) {
    both_families([&] {
        const u64 s = dgram();
        const u16 dead = dead_port();
        const Handle event = sync_->create_event(true, false, "");
        ASSERT_EQ(call("WSAEventSelect", {s, event, 1 /* FD_READ */}), 0u);
        for (int i = 0; i < 2; ++i) {
            ASSERT_EQ(send_to(s, dead, 1), 1u);
            EXPECT_TRUE(signaled(event));
            (void)mem_.write_bytes(kSet, std::vector<Byte>(64, 0xCC).data(), 64);
            ASSERT_EQ(call("WSAEnumNetworkEvents", {s, event, kSet}), 0u);
            EXPECT_EQ(mem_.read_u32(kSet).value(), 1u);
            EXPECT_EQ(mem_.read_u32(kSet + 4).value(), 0u);  // iErrorCode[FD_READ_BIT]
            expect_recv_error("event_recv", s, kReset);
        }
        (void)call("closesocket", {s});
    });
}

// ov_post, ov_wait, ov_result, ov_two
TEST_P(Ws2DatagramErrorTest, PendingReceiveCompletesWithTheReport) {
    both_families([&] {
        const u64 s = dgram();
        const u16 dead = dead_port();
        wsabuf(64);
        const Handle first = overlapped(kOv), second = overlapped(kOv2);
        ASSERT_EQ(wsarecvfrom(s, kOv), kFailed);
        ASSERT_EQ(wsa_error(), kPending);
        ASSERT_EQ(wsarecv(s, kOv2), kFailed);
        ASSERT_EQ(wsa_error(), kPending);
        ASSERT_EQ(send_to(s, dead, 1), 1u);
        ASSERT_TRUE(signaled(first));
        EXPECT_FALSE(signaled(second, 50));  // ov_two: one report, one receive
        EXPECT_EQ(internal(), kPortUnreachable);
        EXPECT_EQ(internal_high(), 0u);
        expect_from(dead);
        (void)mem_.write_u32(kFlags, 0xDEAD);
        EXPECT_EQ(rc32(call("WSAGetOverlappedResult", {s, kOv, kCount, 0, kFlags})), 0u);
        EXPECT_EQ(wsa_error(), kReset);
        EXPECT_EQ(count(), 0u);
        EXPECT_EQ(mem_.read_u32(kFlags).value(), 0xDEADu);
        ASSERT_EQ(send_to(s, dead, 1), 1u);
        EXPECT_TRUE(signaled(second));
        EXPECT_EQ(internal(kOv2), kPortUnreachable);
        (void)call("closesocket", {s});
    });
}

// ov_post_with_error, ov_post_with_error_event, iocp_with_error,
// ov_from_with_error
TEST_P(Ws2DatagramErrorTest, OverlappedReceiveFailsAtOnceWhenAReportWaits) {
    both_families([&] {
        const u64 s = dgram();
        const u16 dead = dead_port();
        undeliverable(s, dead);
        wsabuf(64);
        const Handle event = overlapped();
        EXPECT_EQ(wsarecvfrom(s, kOv), kFailed);
        EXPECT_EQ(wsa_error(), kReset);
        EXPECT_EQ(count(), 57005u);
        EXPECT_EQ(internal(), 0x103u);
        expect_from(dead);
        EXPECT_FALSE(signaled(event, 20));
        expect_recv_error("taken", s, kWouldBlock);
        (void)call("closesocket", {s});
    });
}

// iocp, ov_routine: the port sees Win32 error 1234, the routine 10054
TEST_P(Ws2DatagramErrorTest, CompletionPortAndRoutineGetTheirCodes) {
    both_families([&] {
        const u64 s = dgram();
        const u16 dead = dead_port();
        wsabuf(64);
        std::atomic<u32> status{0}, error{0}, calls{0};
        mgr_.set_overlapped_completion_callback(
            [&](Handle, u32, GuestAddr, bool, u32 nt, u32 win, bool) {
                status = nt;
                error = win;
                ++calls;
            });
        (void)overlapped();
        ASSERT_EQ(wsarecv(s, kOv), kFailed);
        ASSERT_EQ(wsa_error(), kPending);
        ASSERT_EQ(send_to(s, dead, 1), 1u);
        EXPECT_TRUE(eventually([&] { return calls == 1; }));
        EXPECT_EQ(status, kPortUnreachable);  // nt_status_to_dos_table: 1234
        mgr_.clear_overlapped_completion_callback();
        std::atomic<u32> bytes{57005}, flags{57005};
        calls = 0;
        mgr_.set_wsa_completion_routine_queue(
            [&](u32, GuestAddr, u32 win, u32 n, GuestAddr, u32 f) {
                error = win;
                bytes = n;
                flags = f;
                ++calls;
            });
        (void)overlapped();
        ASSERT_EQ(wsarecv(s, kOv, 0x1234), kFailed);
        ASSERT_EQ(wsa_error(), kPending);
        ASSERT_EQ(send_to(s, dead, 1), 1u);
        EXPECT_TRUE(eventually([&] { return calls == 1; }));
        EXPECT_EQ(error, kReset);
        EXPECT_EQ(bytes, 0u);
        EXPECT_EQ(flags, 0u);
        mgr_.clear_wsa_completion_routine_queue();
        (void)call("closesocket", {s});
    });
}

// len0_recv, len0_wsarecv, len0_ov_with_error, len0_ov_done
TEST_P(Ws2DatagramErrorTest, ReceiveWithoutABufferTakesTheReport) {
    both_families([&] {
        const u64 s = dgram();
        const u16 dead = dead_port();
        undeliverable(s, dead);
        EXPECT_EQ(recv(s, 0), kFailed);
        EXPECT_EQ(wsa_error(), kReset);
        expect_recv_error("len0_recv_then", s, kWouldBlock);
        undeliverable(s, dead);
        wsabuf(0);
        EXPECT_EQ(wsarecv(s), kFailed);
        EXPECT_EQ(wsa_error(), kReset);
        EXPECT_EQ(count(), 57005u);
        expect_recv_error("len0_wsarecv_then", s, kWouldBlock);
        undeliverable(s, dead);
        Handle event = overlapped();
        EXPECT_EQ(wsarecv(s, kOv), kFailed);
        EXPECT_EQ(wsa_error(), kReset);
        EXPECT_EQ(internal(), 0x103u);
        EXPECT_FALSE(signaled(event, 20));
        expect_recv_error("len0_ov_with_error_then", s, kWouldBlock);
        event = overlapped();
        EXPECT_EQ(wsarecv(s, kOv), kFailed);
        ASSERT_EQ(wsa_error(), kPending);
        ASSERT_EQ(send_to(s, dead, 1), 1u);
        EXPECT_TRUE(signaled(event));
        EXPECT_EQ(internal(), kPortUnreachable);
        EXPECT_EQ(internal_high(), 0u);
        expect_recv_error("len0_ov_done_then", s, kWouldBlock);
        (void)call("closesocket", {s});
    });
}

// recvmsg, recvmsg_ov_post, recvmsg_ov_done
TEST_P(Ws2DatagramErrorTest, WsaRecvMsgNamesTheAddress) {
    both_families([&] {
        const u64 s = dgram();
        const u16 dead = dead_port();
        wsabuf(64);
        const u32 p = is64() ? 8 : 4;
        const GuestAddr name_len = kMsg + p, control = is64() ? kMsg + 32 : kMsg + 16;
        const GuestAddr flags = is64() ? kMsg + 48 : kMsg + 24;
        const auto message = [&] {
            (void)mem_.write_bytes(kMsg, std::vector<Byte>(56, 0).data(), 56);
            put_ptr(kMsg, kFrom);
            (void)mem_.write_u32(name_len, 128);
            put_ptr(is64() ? kMsg + 16 : kMsg + 8, kWsabuf);
            (void)mem_.write_u32(is64() ? kMsg + 24 : kMsg + 12, 1);
            (void)mem_.write_u32(control, 64);
            put_ptr(is64() ? kMsg + 40 : kMsg + 20, kSet);
        };
        const auto expect_named = [&] {
            EXPECT_EQ(mem_.read_u32(name_len).value(), address_size());
            EXPECT_EQ(ntohs(mem_.read_u16(kFrom + 2).value()), dead);
            EXPECT_EQ(mem_.read_u32(control).value(), 64u);
            EXPECT_EQ(mem_.read_u32(flags).value(), 0u);
        };
        undeliverable(s, dead);
        message();
        EXPECT_EQ(rc32(call("WSARecvMsg", {s, kMsg, kCount, 0, 0})), kFailed);
        EXPECT_EQ(wsa_error(), kReset);
        EXPECT_EQ(count(), 57005u);
        expect_named();
        message();
        const Handle event = overlapped();
        EXPECT_EQ(rc32(call("WSARecvMsg", {s, kMsg, kCount, kOv, 0})), kFailed);
        ASSERT_EQ(wsa_error(), kPending);
        ASSERT_EQ(send_to(s, dead, 1), 1u);
        ASSERT_TRUE(signaled(event));
        EXPECT_EQ(internal(), kPortUnreachable);
        expect_named();
        (void)call("closesocket", {s});
    });
}

// conn_*
TEST_P(Ws2DatagramErrorTest, ConnectedSocketSendsOnAndReportsEach) {
    both_families([&] {
        const u64 s = dgram();
        const u16 dead = dead_port();
        ASSERT_EQ(connect_to(s, dead), 0u);
        ASSERT_EQ(send(s, 1), 1u);
        ASSERT_TRUE(reports(s, 1));
        ASSERT_EQ(send(s, 1), 1u);  // conn_send_again
        ASSERT_TRUE(reports(s, 2));
        expect_recv_error("conn_recv_1", s, kReset);
        expect_recv_error("conn_recv_2", s, kReset);
        expect_recv_error("conn_recv_3", s, kWouldBlock);
        ASSERT_EQ(send(s, 1), 1u);
        ASSERT_TRUE(reports(s, 1));
        (void)mem_.write_u32(kFlags, 0xCCCC);
        (void)mem_.write_u32(kCount, 4);
        EXPECT_EQ(call("getsockopt", {s, 0xFFFF, 0x1007, kFlags, kCount}), 0u);
        EXPECT_EQ(mem_.read_u32(kFlags).value(), 0u);  // conn_so_error
        EXPECT_EQ(recvfrom(s), kFailed);
        EXPECT_EQ(wsa_error(), kReset);
        expect_from(dead);

        // The socket works when the peer appears (conn_send_alive).
        const u64 peer = call("socket", {family(), 2, 17});
        loopback(kPeer, dead);
        ASSERT_EQ(call("bind", {peer, kPeer, address_size()}), 0u);
        set_nb(peer, 1);
        EXPECT_EQ(send(s, 3), 3u);
        EXPECT_TRUE(eventually([&] { return recv(peer) == 3; }));
        (void)call("closesocket", {peer});

        // A report survives a new connect (conn_reconnect_recv).
        ASSERT_EQ(send(s, 1), 1u);
        ASSERT_TRUE(reports(s, 1));
        ASSERT_EQ(connect_to(s, dead_port()), 0u);
        expect_recv_error("conn_reconnect_recv", s, kReset);
        (void)call("closesocket", {s});
    });
}

// conn_off_recv, conn_off_send; and select does not end for the host's error
TEST_P(Ws2DatagramErrorTest, ConnectedSocketReportsNothingWhenTurnedOff) {
    both_families([&] {
        const u64 s = dgram();
        ASSERT_EQ(connect_to(s, dead_port()), 0u);
        ASSERT_EQ(control(s, kConnreset, 0, 4), 0u);
        for (int i = 0; i < 5; ++i) {
            EXPECT_EQ(send(s, 1), 1u);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        (void)mem_.write_u32(kSet, 1);
        put_ptr(kSet + (is64() ? 8 : 4), s);
        (void)mem_.write_u32(kSet + 0x300, 0);
        (void)mem_.write_u32(kSet + 0x304, 30000);
        EXPECT_EQ(call("select", {0, kSet, 0, 0, kSet + 0x300}), 0u);
        EXPECT_EQ(send(s, 1), 1u);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        put_ptr(kSet, s);
        (void)mem_.write_u16(kSet + (is64() ? 8 : 4), 0x0100);
        EXPECT_EQ(call("WSAPoll", {kSet, 1, 30}), 0u);
        EXPECT_EQ(send(s, 1), 1u);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        expect_recv_error("conn_off_recv", s, kWouldBlock);
        (void)call("closesocket", {s});
    });
}

// reset_off, reset_on, reset_on_nothing_kept, reset_off_pending, reset_value_2
TEST_P(Ws2DatagramErrorTest, ConnresetTurnsReportsOffAndOn) {
    both_families([&] {
        const u64 s = dgram(), loud = dgram();
        const u16 dead = dead_port();
        // `loud` shows when the answers to earlier datagrams are through.
        const auto quiet_send = [&] {
            ASSERT_EQ(send_to(s, dead, 1), 1u);
            undeliverable(loud, dead);
            expect_recv_error("loud", loud, kReset);
        };
        ASSERT_EQ(control(s, kConnreset, 0, 4), 0u);
        EXPECT_EQ(count(), 57005u);
        quiet_send();
        expect_recv_error("reset_off_recv", s, kWouldBlock);
        ASSERT_EQ(control(s, kConnreset, 1, 4), 0u);
        expect_recv_error("reset_on_nothing_kept", s, kWouldBlock);
        undeliverable(s, dead);
        ASSERT_EQ(control(s, kConnreset, 0, 4), 0u);
        expect_recv_error("reset_off_pending_recv", s, kReset);
        ASSERT_EQ(control(s, kConnreset, 2, 4), 0u);
        undeliverable(s, dead);
        expect_recv_error("reset_value_2_recv", s, kReset);
        (void)call("closesocket", {s});
        (void)call("closesocket", {loud});
    });
}

// reset_in*, reset_null4, reset_tcp, net_*
TEST_P(Ws2DatagramErrorTest, ControlCodesCheckTheirInput) {
    startup();
    const u64 s = dgram();
    const u64 tcp = call("socket", {2, 1, 6});
    for (const u32 code : {kConnreset, kNetreset}) {
        SCOPED_TRACE(code);
        for (const u32 bytes : {1u, 2u, 3u, 5u, 8u}) {
            EXPECT_EQ(control(s, code, 0, bytes), 0u) << bytes;
            EXPECT_EQ(count(), 57005u);
        }
        EXPECT_EQ(control(s, code, 1, 0), kFailed);
        EXPECT_EQ(wsa_error(), kFault);
        EXPECT_EQ(control(s, code, 1, 4, /*null=*/true), kFailed);
        EXPECT_EQ(wsa_error(), kFault);
        EXPECT_EQ(count(), 57005u);
        EXPECT_EQ(control(tcp, code, 1, 4), kFailed);
        EXPECT_EQ(wsa_error(), kInvalid);
        EXPECT_EQ(control(s, code, 1, 4), 0u);
    }
    // Only the bytes given count: 0x100 in one byte is FALSE.
    ASSERT_EQ(control(s, kConnreset, 0x100, 1), 0u);
    ASSERT_EQ(connect_to(s, dead_port()), 0u);
    EXPECT_EQ(send(s, 1), 1u);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    expect_recv_error("one byte", s, kWouldBlock);
    // net_off_port_unreachable: the other code has nothing to do with it.
    ASSERT_EQ(control(s, kConnreset, 1, 4), 0u);
    ASSERT_EQ(control(s, kNetreset, 0, 4), 0u);
    EXPECT_EQ(send(s, 1), 1u);
    ASSERT_TRUE(reports(s, 1));
    expect_recv_error("net_off_port_unreachable", s, kReset);
}

// A dual-stack socket hears about its IPv4 peers, in mapped form.
TEST_P(Ws2DatagramErrorTest, DualStackSocketReportsAMappedAddress) {
    startup();
    v6_ = true;
    const u64 s = call("socket", {23, 2, 17});
    (void)mem_.write_u32(kFlags, 0);
    ASSERT_EQ(call("setsockopt", {s, 41, 27 /* IPV6_V6ONLY */, kFlags, 4}), 0u);
    (void)mem_.write_bytes(kPeer, std::vector<Byte>(28, 0).data(), 28);
    (void)mem_.write_u16(kPeer, 23);
    ASSERT_EQ(call("bind", {s, kPeer, 28}), 0u);
    set_nb(s, 1);
    v6_ = false;
    const u16 dead = dead_port();
    v6_ = true;
    (void)mem_.write_u16(kPeer + 2, htons(dead));
    (void)mem_.write_u16(kPeer + 18, 0xFFFF);
    (void)mem_.write_u32(kPeer + 20, htonl(INADDR_LOOPBACK));
    ASSERT_EQ(rc32(call("sendto", {s, kBuf, 1, 0, kPeer, 28})), 1u);
    ASSERT_TRUE(reports(s, 1));
    EXPECT_EQ(recvfrom(s), kFailed);
    EXPECT_EQ(wsa_error(), kReset);
    expect_from(dead);
    EXPECT_EQ(mem_.read_u16(kFrom + 18).value(), 0xFFFF);
    EXPECT_EQ(mem_.read_u32(kFrom + 20).value(), htonl(INADDR_LOOPBACK));
}

INSTANTIATE_TEST_SUITE_P(BothBitness, Ws2DatagramErrorTest, ::testing::Bool(),
                         [](const auto& param) { return param.param ? "x64" : "x86"; });

}  // namespace vitreo::winapi::ws2_contract_test
