/// @file test_ws2_32_poll.cpp
/// @brief WSAPoll, pinned to tools/oracle_probe/ws2_poll_probe.expected (x64)
///        and .x86.expected (x86). The comments name the probe's lines.

#include "ws2_32_contract_fixture.hpp"

#include <chrono>
#include <initializer_list>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;

namespace vitreo::winapi::ws2_contract_test {

namespace {

constexpr u16 kW = 0x0010;   // POLLWRNORM
constexpr u16 kR = 0x0100;   // POLLRDNORM
constexpr u16 kB = 0x0200;   // POLLRDBAND
constexpr u16 kRW = kR | kW;
constexpr u16 kNval = 0x0004;
constexpr u16 kUntouched = 0x5555;
constexpr u32 kFailed = 0xFFFFFFFFu;
constexpr GuestAddr kArray = kData + 0x20000;

using Clock = std::chrono::steady_clock;

} // namespace

class Ws2PollTest : public Ws2ContractTest {
protected:
    struct Slot {
        u64 fd;
        u16 events;
    };

    [[nodiscard]] GuestAddr slot_at(usize i) const {
        return kArray + static_cast<GuestAddr>(i) * (is64() ? 16 : 8);
    }
    [[nodiscard]] u32 events_offset() const { return is64() ? 8 : 4; }  // layout

    void write_slots(std::initializer_list<Slot> slots) {
        usize i = 0;
        for (const Slot& s : slots) {
            if (is64()) (void)mem_.write_u64(slot_at(i), s.fd);
            else (void)mem_.write_u32(slot_at(i), static_cast<u32>(s.fd));
            (void)mem_.write_u16(slot_at(i) + events_offset(), s.events);
            (void)mem_.write_u16(slot_at(i) + events_offset() + 2, kUntouched);
            ++i;
        }
    }
    u32 poll(std::initializer_list<Slot> slots, int timeout) {
        write_slots(slots);
        return rc32(call("WSAPoll", {kArray, slots.size(), static_cast<u32>(timeout)}));
    }
    u16 revents(usize i = 0) {
        return mem_.read_u16(slot_at(i) + events_offset() + 2).value();
    }
    /// Expect one socket's answer: 0 means "nothing to report".
    void expect(const char* line, u64 s, u16 events, u16 wanted) {
        SCOPED_TRACE(line);
        EXPECT_EQ(poll({{s, events}}, 0), wanted != 0 ? 1u : 0u);
        EXPECT_EQ(revents(), wanted);
    }
    void send_bytes(u64 s, const char* text, u32 flags = 0) {
        const auto n = static_cast<u32>(std::strlen(text));
        put_str(kData + 0x100, text);
        ASSERT_EQ(rc32(call("send", {s, kData + 0x100, n, flags})), n);
        settle();
    }
    u32 receive(u64 s, u32 flags = 0) {
        return rc32(call("recv", {s, kData + 0x200, 64, flags}));
    }
    static void settle() { std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
    void reset_close(u64 s) {
        (void)mem_.write_u16(kData + 0x300, 1);
        (void)mem_.write_u16(kData + 0x302, 0);
        ASSERT_EQ(call("setsockopt", {s, 0xFFFF, 0x0080, kData + 0x300, 4}), 0u);
        ASSERT_EQ(call("closesocket", {s}), 0u);
        settle();
    }
    u16 dead_port() {
        const u64 s = bound(1, 6);
        const u16 port = port_of(s);
        (void)call("closesocket", {s});
        return port;
    }
};

TEST_P(Ws2PollTest, ConnectedStream) {
    startup();
    u64 c = 0, a = 0;
    tcp_pair(&c, &a);
    expect("idle_rw", c, kRW, kW);
    expect("idle_r", c, kR, 0);
    expect("events_0", c, 0, 0);
    send_bytes(a, "abc");
    expect("data_rw", c, kRW, kRW);
    expect("data_pollin", c, kR | kB, kR);
    expect("data_band_only", c, kB, 0);
    expect("data_w_only", c, kW, kW);
    expect("data_events_0", c, 0, 0);
    EXPECT_EQ(receive(c), 3u);
    send_bytes(a, "!", 1);
    expect("oob_rw", c, kRW, kW);
    expect("oob_band", c, kB, kB);
    expect("oob_pollin", c, kR | kB, kB);
}

TEST_P(Ws2PollTest, PeerFinIsAHangup) {
    startup();
    u64 c = 0, a = 0;
    tcp_pair(&c, &a);
    send_bytes(a, "q");
    ASSERT_EQ(call("shutdown", {a, 1}), 0u);
    settle();
    expect("fin_unread", c, kRW, 0x112);
    EXPECT_EQ(receive(c), 1u);
    expect("fin", c, kRW, 0x12);
    expect("fin_w_only", c, kW, 0x12);
    expect("fin_events_0", c, 0, 0x2);
    EXPECT_EQ(receive(c), 0u);
    expect("fin_read", c, kRW, 0x12);
    expect("fin_sender", a, kRW, kW);
    ASSERT_EQ(call("shutdown", {c, 1}), 0u);
    settle();
    expect("both_fin_c", c, kRW, 0x12);
    expect("both_fin_a", a, kRW, 0x12);

    tcp_pair(&c, &a);
    ASSERT_EQ(call("closesocket", {a}), 0u);
    settle();
    expect("peer_closed", c, kRW, 0x12);
}

TEST_P(Ws2PollTest, PeerResetIsAHangupWithAnError) {
    startup();
    u64 c = 0, a = 0;
    tcp_pair(&c, &a);
    reset_close(a);
    expect("reset_rw", c, kRW, 0x13);
    expect("reset_events_0", c, 0, 0x3);
    EXPECT_EQ(receive(c), kFailed);
    EXPECT_EQ(wsa_error(), 10054u);
    expect("reset_after_recv", c, kRW, 0x13);

    tcp_pair(&c, &a);
    send_bytes(a, "abc");
    reset_close(a);
    expect("reset_unread", c, kRW, 0x13);
}

TEST_P(Ws2PollTest, OwnShutdownIsNoHangup) {
    startup();
    u64 c = 0, a = 0;
    tcp_pair(&c, &a);
    ASSERT_EQ(call("shutdown", {c, 0}), 0u);
    expect("own_shut_rd", c, kRW, kW);
    ASSERT_EQ(call("shutdown", {c, 1}), 0u);
    expect("own_shut_both", c, kRW, kW);
    // The host reports this socket at once, every time: the wait still lasts.
    const auto start = Clock::now();
    EXPECT_EQ(poll({{c, kR}}, 60), 0u);  // own_shut_both_r
    EXPECT_EQ(revents(), 0u);
    EXPECT_GE(Clock::now() - start, std::chrono::milliseconds(59));
    ASSERT_EQ(call("closesocket", {a}), 0u);
    settle();
    expect("own_shut_both_peer_closed", c, kRW, 0x12);
}

TEST_P(Ws2PollTest, UnconnectedAndListening) {
    startup();
    const u64 fresh = call("socket", {2, 1, 6});
    expect("tcp_fresh", fresh, kRW, 0);
    expect("tcp_bound", bound(1, 6), kRW, 0);
    const u64 l = tcp_listener();
    expect("listen_idle", l, kRW, 0);
    set_nb(fresh, 1);
    loop4(kData, port_of(l));
    (void)call("connect", {fresh, kData, 16});
    EXPECT_EQ(poll({{fresh, kRW}}, 2000), 1u);  // connect_ok
    EXPECT_EQ(revents(), kW);
    settle();
    expect("listen_pending", l, kRW, kR);
}

TEST_P(Ws2PollTest, RefusedConnectNeedsAWriteRequest) {
    startup();
    const u64 c = call("socket", {2, 1, 6});
    set_nb(c, 1);
    loop4(kData, dead_port());
    (void)call("connect", {c, kData, 16});
    EXPECT_EQ(poll({{c, kRW}}, 5000), 1u);  // connect_refused
    EXPECT_EQ(revents(), 0x13);
    expect("connect_refused_again", c, kRW, 0x13);
    expect("connect_refused_r", c, kR, 0);
    expect("connect_refused_0", c, 0, 0);
}

TEST_P(Ws2PollTest, Datagram) {
    startup();
    const u64 u = bound(2, 17), v = bound(2, 17);
    expect("udp_idle", u, kRW, kW);
    loop4(kData, port_of(u));
    ASSERT_EQ(call("sendto", {v, kData + 0x100, 0, 0, kData, 16}), 0u);
    settle();
    expect("udp_empty_datagram", u, kRW, kRW);
    EXPECT_EQ(receive(u), 0u);
    ASSERT_EQ(call("shutdown", {u, 0}), 0u);
    expect("udp_shut_rd", u, kRW, kW);
    expect("udp_unbound", call("socket", {2, 2, 17}), kRW, kW);
}

TEST_P(Ws2PollTest, EventsOutsideTheSupportedSetFail) {
    startup();
    u64 c = 0, a = 0;
    tcp_pair(&c, &a);
    // ev_pollpri, ev_pollpri_w, ev_err, ev_hup, ev_nval, ev_wrband, ev_unknown_*
    for (const u16 events : {0x0400, 0x0410, 0x0001, 0x0002, 0x0004, 0x0020, 0x1000, 0x8000}) {
        SCOPED_TRACE(events);
        EXPECT_EQ(poll({{c, static_cast<u16>(events)}}, 0), kFailed);
        EXPECT_EQ(wsa_error(), 10022u);
        EXPECT_EQ(revents(), 0u);
    }
    EXPECT_EQ(poll({{0x7F0, 0x0400}, {c, kRW}}, 0), kFailed);  // invalid_bad_events
    EXPECT_EQ(wsa_error(), 10022u);
    EXPECT_EQ(revents(0), 0u);
    EXPECT_EQ(revents(1), kUntouched);
    EXPECT_EQ(poll({{c, kRW}, {c, 0x0400}}, 0), kFailed);  // bad_events_second
    EXPECT_EQ(wsa_error(), 10022u);
    EXPECT_EQ(revents(0), 0u);
    EXPECT_EQ(revents(1), 0u);
    EXPECT_EQ(poll({{0x7F0, kRW}, {c, 0x0400}}, 0), kFailed);  // invalid_then_bad_events
    EXPECT_EQ(wsa_error(), 10022u);
    EXPECT_EQ(revents(0), kNval);
    EXPECT_EQ(revents(1), 0u);
}

TEST_P(Ws2PollTest, NegativeAndInvalidSockets) {
    startup();
    u64 c = 0, a = 0;
    tcp_pair(&c, &a);
    const u64 minus5 = is64() ? ~u64{4} : u64{0xFFFFFFFB};
    // negative_only, negative_5_only, invalid_only
    for (const u64 bad : {invalid_socket(), minus5, u64{0x7F0}}) {
        SCOPED_TRACE(bad);
        EXPECT_EQ(poll({{bad, kRW}}, 0), kFailed);
        EXPECT_EQ(wsa_error(), 10038u);
        EXPECT_EQ(revents(), kNval);
    }
    const u64 closed = call("socket", {2, 1, 6});
    ASSERT_EQ(call("closesocket", {closed}), 0u);
    // negative_first, invalid_first, closed_first, zero_first: marked, not counted
    for (const u64 bad : {invalid_socket(), u64{0x7F0}, closed, u64{0}}) {
        SCOPED_TRACE(bad);
        EXPECT_EQ(poll({{bad, kRW}, {c, kRW}}, 0), 1u);
        EXPECT_EQ(revents(0), kNval);
        EXPECT_EQ(revents(1), kW);
    }
    EXPECT_EQ(poll({{invalid_socket(), 0x0400}, {c, kRW}}, 0), 1u);  // negative_bad_events
    EXPECT_EQ(revents(0), kNval);
    EXPECT_EQ(revents(1), kW);
    // negative_and_idle, invalid_and_idle: they do not end the wait
    for (const u64 bad : {invalid_socket(), u64{0x7F0}}) {
        SCOPED_TRACE(bad);
        const auto start = Clock::now();
        EXPECT_EQ(poll({{bad, kRW}, {c, kR}}, 60), 0u);
        EXPECT_GE(Clock::now() - start, std::chrono::milliseconds(59));
        EXPECT_EQ(revents(0), kNval);
        EXPECT_EQ(revents(1), 0u);
    }
}

// The result counts sockets, not entries.
TEST_P(Ws2PollTest, ASocketListedTwiceCountsOnce) {
    startup();
    const u64 u = bound(2, 17), v = bound(2, 17);
    EXPECT_EQ(poll({{u, kRW}, {u, kR}}, 0), 1u);  // same_twice
    EXPECT_EQ(revents(0), kW);
    EXPECT_EQ(revents(1), 0u);
    EXPECT_EQ(poll({{u, kRW}, {u, kRW}}, 0), 1u);  // same_twice_both
    EXPECT_EQ(revents(0), kW);
    EXPECT_EQ(revents(1), kW);
    EXPECT_EQ(poll({{u, kRW}, {v, kRW}}, 0), 2u);  // two_sockets
    EXPECT_EQ(poll({{u, kRW}, {v, kRW}, {u, kRW}}, 0), 2u);  // first_again
    EXPECT_EQ(revents(2), kW);
    // fds_3000: the array has no size limit.
    for (usize i = 0; i < 3000; ++i) {
        if (is64()) (void)mem_.write_u64(slot_at(i), u);
        else (void)mem_.write_u32(slot_at(i), static_cast<u32>(u));
        (void)mem_.write_u16(slot_at(i) + events_offset(), kRW);
    }
    EXPECT_EQ(rc32(call("WSAPoll", {kArray, 3000, 0})), 1u);
    EXPECT_EQ(revents(2999), kW);
}

// A 64-bit SOCKET is compared whole: its low half may look like a live socket.
TEST_P(Ws2PollTest, HighHalfOfASocketCounts) {
    if (!is64()) GTEST_SKIP() << "a SOCKET has 32 bits on x86";
    startup();
    const u64 u = bound(2, 17);
    EXPECT_EQ(poll({{u | (u64{1} << 32), kRW}}, 0), kFailed);
    EXPECT_EQ(wsa_error(), 10038u);
    EXPECT_EQ(mem_.read_u64(slot_at(0)).value(), u | (u64{1} << 32));
}

TEST_P(Ws2PollTest, ArrayArguments) {
    startup();
    const u64 u = bound(2, 17);
    write_slots({{u, kRW}});
    EXPECT_EQ(rc32(call("WSAPoll", {kArray, 0, 60})), kFailed);  // fds_0_wait
    EXPECT_EQ(wsa_error(), 10022u);
    EXPECT_EQ(rc32(call("WSAPoll", {0, 1, 0})), kFailed);  // null_array
    EXPECT_EQ(wsa_error(), 10014u);
    EXPECT_EQ(rc32(call("WSAPoll", {0, 0, 0})), kFailed);  // null_array_0
    EXPECT_EQ(wsa_error(), 10022u);
    EXPECT_EQ(rc32(call("WSAPoll", {0x10, 1, 0})), kFailed);  // bad_array
    EXPECT_EQ(wsa_error(), 10014u);
    (void)call("WSASetLastError", {0xDEAD});
    EXPECT_EQ(poll({{u, kRW}}, 0), 1u);
    EXPECT_EQ(wsa_error(), 0u);  // last_error_on_success
    ASSERT_EQ(call("WSACleanup", {}), 0u);
    EXPECT_EQ(poll({{u, kRW}}, 0), kFailed);  // after_cleanup
    EXPECT_EQ(wsa_error(), 10093u);
}

TEST_P(Ws2PollTest, DataEndsAWait) {
    startup();
    u64 c = 0, a = 0;
    tcp_pair(&c, &a);
    const int fd = mgr_.get_native_fd(static_cast<u32>(a));
    std::thread sender([fd] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        (void)!::write(fd, "z", 1);
    });
    EXPECT_EQ(poll({{c, kR}}, -1), 1u);  // woken_by_data
    EXPECT_EQ(revents(), kR);
    sender.join();
}

TEST_P(Ws2PollTest, UrgentDataEndsAWait) {
    startup();
    u64 c = 0, a = 0;
    tcp_pair(&c, &a);
    const int fd = mgr_.get_native_fd(static_cast<u32>(a));
    std::thread sender([fd] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        (void)::send(fd, "!", 1, MSG_OOB);
    });
    const auto start = Clock::now();
    EXPECT_EQ(poll({{c, kR | kB}}, 2000), 1u);
    EXPECT_LT(Clock::now() - start, std::chrono::milliseconds(1000));
    EXPECT_EQ(revents(), kB);  // oob_pollin
    sender.join();
}

TEST_P(Ws2PollTest, ClosingTheSocketEndsAWait) {
    startup();
    u64 c = 0, a = 0;
    tcp_pair(&c, &a);
    for (const u64 s : {c, bound(2, 17)}) {  // closed_while_waiting, udp_closed_while_waiting
        SCOPED_TRACE(s);
        std::thread closer([this, s] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            (void)mgr_.close_socket(static_cast<u32>(s));
        });
        const auto start = Clock::now();
        EXPECT_EQ(poll({{s, kR}}, 2000), 1u);
        EXPECT_LT(Clock::now() - start, std::chrono::milliseconds(1000));
        EXPECT_EQ(revents(), kNval);
        closer.join();
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, Ws2PollTest, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace vitreo::winapi::ws2_contract_test
