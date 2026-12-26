/// @file test_ws2_32_datagram_send.cpp
/// @brief Long datagrams, socket buffer sizes and sends to an address on a
///        connected UDP socket, pinned to tools/oracle_probe/
///        ws2_udp_size_probe.expected and ws2_udp_connected_sendto_probe
///        .expected (x64) and .x86.expected (x86, the same lines). The comments
///        name the probes' lines.

#include "ws2_datagram_fixture.hpp"

using namespace vitreo;
using namespace vitreo::winapi;

namespace vitreo::winapi::ws2_contract_test {

class Ws2DatagramSendTest : public Ws2DatagramTest {
protected:
    static constexpr GuestAddr kLong = kData + 0x20000;
    static constexpr GuestAddr kIn = kData + 0x40000;
    static constexpr u32 kTooLong = 10040;

    void SetUp() override {
        Ws2DatagramTest::SetUp();
        std::vector<Byte> bytes(70000);
        for (usize i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<Byte>(i * 7 + (i >> 8));
        (void)mem_.write_bytes(kLong, bytes.data(), bytes.size());
    }
    u32 send_long(u64 s, u16 port, u32 bytes) {
        loopback(kPeer, port);
        return rc32(call("sendto", {s, kLong, bytes, 0, kPeer, address_size()}));
    }
    /// The next datagram's length, kFailed when none comes; checks its bytes.
    u32 take(u64 s, u32 capacity = 70000) {
        u32 got = kFailed;
        (void)eventually([&] {
            got = rc32(call("recv", {s, kIn, capacity, 0}));
            return got != kFailed || wsa_error() != kWouldBlock;
        });
        if (got == kFailed || got == 0) return got;
        std::vector<Byte> sent(got), received(got);
        (void)mem_.read_bytes(kLong, sent.data(), got);
        (void)mem_.read_bytes(kIn, received.data(), got);
        EXPECT_EQ(sent, received);
        return got;
    }
    bool nothing(u64 s) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return recv(s) == kFailed && wsa_error() == kWouldBlock;
    }
    u32 option(u64 s, u32 name) {
        (void)mem_.write_u32(kFlags, 0xCCCCCCCC);
        (void)mem_.write_u32(kCount, 4);
        EXPECT_EQ(call("getsockopt", {s, 0xFFFF, name, kFlags, kCount}), 0u);
        return mem_.read_u32(kFlags).value();
    }
    u32 set_option(u64 s, u32 level, u32 name, u32 value, u32 bytes = 4) {
        (void)mem_.write_u32(kFlags, value);
        (void)mem_.write_u32(kFlags + 4, 0);
        return rc32(call("setsockopt", {s, level, name, kFlags, bytes}));
    }
    void two_wsabufs(u32 first, u32 second) {
        const u32 p = is64() ? 8 : 4;
        (void)mem_.write_u32(kWsabuf, first);
        put_ptr(kWsabuf + p, kLong);
        (void)mem_.write_u32(kWsabuf + 2 * p, second);
        put_ptr(kWsabuf + 3 * p, kLong + first);
        (void)mem_.write_u32(kCount, 57005);
    }
    /// WSASendTo, or without a port WSASend.
    u32 wsasend(u64 s, u16 port, GuestAddr ov = 0) {
        if (port == 0) return rc32(call("WSASend", {s, kWsabuf, 2, kCount, 0, ov, 0}));
        loopback(kPeer, port);
        return rc32(call("WSASendTo",
                         {s, kWsabuf, 2, kCount, 0, kPeer, address_size(), ov, 0}));
    }
};

// sendto_*, max_msg_size, maxdg
TEST_P(Ws2DatagramSendTest, DatagramsGoUpToTheLimit) {
    both_families([&] {
        const u64 a = dgram(), b = dgram();
        const u16 port = local_port(b);
        const u32 limit = v6_ ? 65527u : 65507u;
        for (const u32 name : {0x2003u, 0x7009u, 0x700Au}) EXPECT_EQ(option(a, name), limit);
        for (const u32 bytes : {1472u, 9216u, 9217u, 65487u, 65507u, limit}) {
            SCOPED_TRACE(bytes);
            EXPECT_EQ(send_long(a, port, bytes), bytes);
            EXPECT_EQ(take(b), bytes);
        }
        for (const u32 bytes : {limit + 1, 65535u, 65536u, 69000u}) {
            SCOPED_TRACE(bytes);
            EXPECT_EQ(send_long(a, port, bytes), kFailed);
            EXPECT_EQ(wsa_error(), kTooLong);
        }
        EXPECT_TRUE(nothing(b));
        // short_buffer: the rest of the datagram is gone.
        EXPECT_EQ(send_long(a, port, 65000), 65000u);
        EXPECT_EQ(take(b, 1000), kFailed);
        EXPECT_EQ(wsa_error(), kTooLong);
        EXPECT_TRUE(nothing(b));
        (void)call("closesocket", {a});
        (void)call("closesocket", {b});
    });
}

// wsasendto_*, wsasend_*, send_65000, send_65536
TEST_P(Ws2DatagramSendTest, OverlappedTooLongDatagramCompletesWithTheError) {
    both_families([&] {
        const u64 a = dgram(), b = dgram();
        const u16 port = local_port(b);
        for (const bool connected : {false, true}) {
            SCOPED_TRACE(connected ? "WSASend" : "WSASendTo");
            if (connected) {
                ASSERT_EQ(connect_to(a, port), 0u);
                EXPECT_EQ(rc32(call("send", {a, kLong, 65000, 0})), 65000u);
                EXPECT_EQ(take(b), 65000u);
                EXPECT_EQ(rc32(call("send", {a, kLong, 65536, 0})), kFailed);
                EXPECT_EQ(wsa_error(), kTooLong);
            }
            const u16 to = connected ? u16{0} : port;
            two_wsabufs(40000, 25000);
            EXPECT_EQ(wsasend(a, to), 0u);
            EXPECT_EQ(count(), 65000u);
            EXPECT_EQ(take(b), 65000u);
            Handle event = overlapped();
            EXPECT_EQ(wsasend(a, to, kOv), 0u);
            EXPECT_TRUE(signaled(event));
            EXPECT_EQ(internal(), 0u);
            EXPECT_EQ(internal_high(), 65000u);
            EXPECT_EQ(take(b), 65000u);
            two_wsabufs(40000, 30000);
            EXPECT_EQ(wsasend(a, to), kFailed);
            EXPECT_EQ(wsa_error(), kTooLong);
            EXPECT_EQ(count(), 57005u);
            event = overlapped();
            EXPECT_EQ(wsasend(a, to, kOv), kFailed);
            EXPECT_EQ(wsa_error(), kPending);
            EXPECT_EQ(count(), 57005u);
            EXPECT_TRUE(signaled(event));
            EXPECT_EQ(internal(), 0xC0000206u);
            EXPECT_EQ(internal_high(), 0u);
            EXPECT_EQ(rc32(call("WSAGetOverlappedResult", {a, kOv, kCount, 0, kFlags})), 0u);
            EXPECT_EQ(wsa_error(), kTooLong);
            EXPECT_TRUE(nothing(b));
        }
        (void)call("closesocket", {a});
        (void)call("closesocket", {b});
    });
}

// udp_rcvbuf, udp_sndbuf, tcp_rcvbuf, tcp_sndbuf
TEST_P(Ws2DatagramSendTest, EveryBufferSizeIsAcceptedAndReadBack) {
    startup();
    for (const u32 value : {0u, 1u, 255u, 8192u, 1000000u, 8388608u, 8388609u, 16777216u,
                            0x40000000u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu}) {
        SCOPED_TRACE(value);
        for (const u32 type : {1u, 2u}) {
            const u64 s = call("socket", {2, type, 0});
            for (const u32 name : {0x1002u, 0x1001u}) {
                EXPECT_EQ(set_option(s, 0xFFFF, name, value), 0u);
                EXPECT_EQ(option(s, name), value);
            }
            (void)call("closesocket", {s});
        }
    }
}

// sndbuf100_send_*, sndbuf0_*, rcvbuf10000_60000x4, rcvbuf1_1000x4,
// rcvbuf0_1000x4, rcvbuf1000000_1000x900
TEST_P(Ws2DatagramSendTest, SmallBuffersStillPassLongDatagrams) {
    startup();
    const u64 a = dgram(), b = dgram();
    const u16 port = local_port(b);
    for (const u32 value : {100u, 0u}) {
        SCOPED_TRACE(value);
        ASSERT_EQ(set_option(a, 0xFFFF, 0x1001, value), 0u);
        for (const u32 bytes : {1000u, 60000u}) {
            EXPECT_EQ(send_long(a, port, bytes), bytes);
            EXPECT_EQ(take(b), bytes);
        }
    }
    for (const u32 value : {10000u, 1u, 0u}) {
        SCOPED_TRACE(value);
        ASSERT_EQ(set_option(b, 0xFFFF, 0x1002, value), 0u);
        EXPECT_EQ(send_long(a, port, 60000), 60000u);
        EXPECT_EQ(take(b), 60000u);
    }
    ASSERT_EQ(set_option(b, 0xFFFF, 0x1002, 1000000), 0u);
    for (int i = 0; i < 900; ++i) ASSERT_EQ(send_long(a, port, 1000), 1000u);
    u32 kept = 0;
    while (take(b) == 1000u && ++kept < 900) {
    }
    EXPECT_EQ(kept, 900u);
}

// to_*, flags, send_flags, wsasendto_*, wsasendmsg_*, recv_from_*: wherever a
// connected socket sends, it stays connected, and its port is the sender's.
TEST_P(Ws2DatagramSendTest, ConnectedSocketSendsToAnyAddress) {
    both_families([&] {
        const u64 s = dgram(), peer = dgram(), other = dgram();
        const u16 mine = local_port(s), at_peer = local_port(peer), at_other = local_port(other);
        ASSERT_EQ(connect_to(s, at_peer), 0u);
        const auto still_connected = [&] {
            (void)mem_.write_u32(kCount, 28);
            EXPECT_EQ(call("getpeername", {s, kFrom, kCount}), 0u);
            EXPECT_EQ(ntohs(mem_.read_u16(kFrom + 2).value()), at_peer);
            EXPECT_EQ(rc32(call("send", {s, kLong, 3, 0})), 3u);
            EXPECT_EQ(take(peer), 3u);
            EXPECT_TRUE(nothing(peer));
            EXPECT_TRUE(nothing(other));
        };
        const auto from_me = [&](u64 at, u32 bytes) {
            u32 got = kFailed;
            (void)eventually([&] { return (got = recvfrom(at)) != kFailed; });
            EXPECT_EQ(got, bytes);
            expect_from(mine);
        };
        const auto sendto = [&](u16 port, u32 bytes, u32 flags = 0, i64 length = -1) {
            loopback(kPeer, port);
            return rc32(call("sendto", {s, kLong, bytes, flags, kPeer,
                                        length < 0 ? address_size() : static_cast<u64>(length)}));
        };
        EXPECT_EQ(sendto(at_peer, 5), 5u);
        from_me(peer, 5);
        still_connected();
        EXPECT_EQ(sendto(at_other, 5), 5u);
        from_me(other, 5);
        still_connected();
        EXPECT_EQ(sendto(at_other, 0), 0u);  // to_other_empty
        from_me(other, 0);
        EXPECT_EQ(sendto(at_other, 5, 0, 0), 5u);  // to_other_len0
        from_me(peer, 5);
        EXPECT_EQ(rc32(call("sendto", {s, kLong, 5, 0, 0, 0})), 5u);  // to_null
        from_me(peer, 5);
        EXPECT_EQ(sendto(at_other, 5, 0, 8), kFailed);  // to_other_len8
        EXPECT_EQ(wsa_error(), kFault);
        still_connected();
        EXPECT_EQ(sendto(at_other, 5, 4), 5u);  // MSG_DONTROUTE
        from_me(other, 5);
        for (const u32 flags : {1u, 2u, 8u, 0x10u, 0x100u, 0x400u, 0x8000u, 0x10000u, ~0u}) {
            SCOPED_TRACE(flags);
            EXPECT_EQ(sendto(at_other, 5, flags), kFailed);
            EXPECT_EQ(wsa_error(), 10045u);
        }
        still_connected();
        EXPECT_EQ(rc32(call("send", {s, kLong, 2, 1 /* MSG_OOB */})), kFailed);
        EXPECT_EQ(wsa_error(), 10045u);
        EXPECT_EQ(rc32(call("send", {s, kLong, 2, 0x8000 /* MSG_PARTIAL */})), 2u);
        from_me(peer, 2);

        two_wsabufs(3, 1);
        EXPECT_EQ(wsasend(s, at_other), 0u);
        EXPECT_EQ(count(), 4u);
        from_me(other, 4);
        EXPECT_EQ(wsasend(s, at_peer), 0u);
        from_me(peer, 4);
        const Handle event = overlapped();
        EXPECT_EQ(wsasend(s, at_other, kOv), 0u);
        EXPECT_TRUE(signaled(event));
        EXPECT_EQ(internal_high(), 4u);
        from_me(other, 4);
        still_connected();

        (void)mem_.write_bytes(kMsg, std::vector<Byte>(56, 0).data(), 56);
        put_ptr(kMsg, kPeer);
        (void)mem_.write_u32(kMsg + (is64() ? 8 : 4), address_size());
        put_ptr(is64() ? kMsg + 16 : kMsg + 8, kWsabuf);
        (void)mem_.write_u32(is64() ? kMsg + 24 : kMsg + 12, 2);
        two_wsabufs(3, 1);
        loopback(kPeer, at_other);
        EXPECT_EQ(call("WSASendMsg", {s, kMsg, 0, kCount, 0, 0}), 0u);
        EXPECT_EQ(count(), 4u);
        from_me(other, 4);
        loopback(kPeer, at_peer);
        EXPECT_EQ(call("WSASendMsg", {s, kMsg, 0, kCount, 0, 0}), 0u);
        from_me(peer, 4);
        still_connected();

        // Datagrams from others stay out (recv_from_other, recv_from_peer).
        EXPECT_EQ(send_long(other, mine, 10), 10u);
        EXPECT_TRUE(nothing(s));
        EXPECT_EQ(send_long(peer, mine, 9), 9u);
        EXPECT_EQ(take(s), 9u);
        for (const u64 socket : {s, peer, other}) (void)call("closesocket", {socket});
    });
}

// order udp4, order udp6, order tcp4, udp4 set / set_len / get_len
TEST_P(Ws2DatagramSendTest, MtuDiscoveryAndDontFragmentExcludeEachOther) {
    startup();
    struct Case {
        u32 family, type, level;
    };
    for (const Case& c : {Case{2, 2, 0}, Case{23, 2, 41}, Case{2, 1, 0}, Case{23, 1, 41}}) {
        SCOPED_TRACE(::testing::Message() << "family " << c.family << " type " << c.type);
        const u32 by_default = c.type == 1 ? 1 : 0;
        const auto get = [&](u64 s, u32 name) {
            (void)mem_.write_u32(kFlags, 0xCC);
            (void)mem_.write_u32(kCount, 4);
            EXPECT_EQ(call("getsockopt", {s, c.level, name, kFlags, kCount}), 0u);
            return mem_.read_u32(kFlags).value();
        };
        constexpr u32 kDf = 14, kDiscover = 71;
        for (u32 value = 0; value < 4; ++value) {
            SCOPED_TRACE(value);
            const u32 df = value == 0 ? by_default : value == 2 ? 0 : 1;
            for (const u32 on : {0u, 1u}) {
                const u64 s = call("socket", {c.family, c.type, 0});
                ASSERT_EQ(set_option(s, c.level, kDiscover, value), 0u);
                EXPECT_EQ(get(s, kDiscover), value);
                EXPECT_EQ(get(s, kDf), df);
                if (value == 0) {
                    EXPECT_EQ(set_option(s, c.level, kDf, on), 0u);
                } else {
                    EXPECT_EQ(set_option(s, c.level, kDf, on), kFailed);
                    EXPECT_EQ(wsa_error(), kInvalid);
                }
                EXPECT_EQ(get(s, kDf), value == 0 ? on : df);
                EXPECT_EQ(get(s, kDiscover), value);
                (void)call("closesocket", {s});

                const u64 t = call("socket", {c.family, c.type, 0});
                ASSERT_EQ(set_option(t, c.level, kDf, on), 0u);
                EXPECT_EQ(set_option(t, c.level, kDiscover, value), kFailed);
                EXPECT_EQ(wsa_error(), kInvalid);
                EXPECT_EQ(get(t, kDf), on);
                EXPECT_EQ(get(t, kDiscover), 0u);
                (void)call("closesocket", {t});
            }
        }
        const u64 s = call("socket", {c.family, c.type, 0});
        for (const u32 value : {4u, 5u, ~0u}) {
            EXPECT_EQ(set_option(s, c.level, kDiscover, value), kFailed);
            EXPECT_EQ(wsa_error(), kInvalid);
        }
        EXPECT_EQ(set_option(s, c.level, kDiscover, 1, 0), kFailed);
        EXPECT_EQ(wsa_error(), kFault);
        for (const u32 bytes : {1u, 2u, 3u, 5u}) {
            EXPECT_EQ(set_option(s, c.level, kDiscover, 0, bytes), 0u) << bytes;
        }
        (void)mem_.write_u32(kCount, 3);
        EXPECT_EQ(rc32(call("getsockopt", {s, c.level, kDiscover, kFlags, kCount})), kFailed);
        EXPECT_EQ(wsa_error(), kFault);
        EXPECT_EQ(mem_.read_u32(kCount).value(), 0u);
        (void)call("closesocket", {s});
    }
    const u64 six = call("socket", {23, 2, 0});
    EXPECT_EQ(set_option(six, 0, 71, 2), kFailed);  // udp6_ipv4_level
    EXPECT_EQ(wsa_error(), kInvalid);
}

INSTANTIATE_TEST_SUITE_P(BothBitness, Ws2DatagramSendTest, ::testing::Bool(),
                         [](const auto& param) { return param.param ? "x64" : "x86"; });

}  // namespace vitreo::winapi::ws2_contract_test
