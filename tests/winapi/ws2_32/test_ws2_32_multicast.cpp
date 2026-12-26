/// @file test_ws2_32_multicast.cpp
/// @brief Which interface multicast leaves by, and joining a group.
///        Expected values: tools/oracle_probe/ws2_multicast_probe.expected
///        (x64) and .x86.expected; the names in the comments are its lines.
///        Every datagram has TTL / hop limit 0 and stays on this machine.

#include "ws2_datagram_fixture.hpp"

namespace vitreo::winapi::ws2_contract_test {
namespace {

constexpr u32 kNoAddress = 10049;
constexpr u32 kInterface = 9, kTtl = 10, kJoin = 12, kLeave = 13;

class Ws2MulticastTest : public Ws2DatagramTest {
protected:
    /// The interface arguments of the probe's join lines.
    enum class On { Default, Loopback, IndexForm, Nobody };

    [[nodiscard]] u32 level() const { return v6_ ? 41 : 0; }
    void address(GuestAddr at, u16 port, const u8 (&v4)[4], const u8 (&v6)[16]) {
        std::vector<Byte> bytes(28, 0);
        bytes[0] = static_cast<Byte>(family());
        bytes[2] = static_cast<Byte>(port >> 8);
        bytes[3] = static_cast<Byte>(port & 0xFF);
        if (v6_) std::memcpy(bytes.data() + 8, v6, 16);
        else std::memcpy(bytes.data() + 4, v4, 4);
        (void)mem_.write_bytes(at, bytes.data(), address_size());
    }
    void group(GuestAddr at, u16 port) {
        address(at, port, {239, 255, 77, 77},
                {0xFF, 0x12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x4D, 0x4D});
    }
    u32 set(u64 s, u32 option, u32 value) {
        (void)mem_.write_u32(kFlags, value);
        return rc32(call("setsockopt", {s, level(), option, kFlags, 4}));
    }
    u32 get(u64 s, u32 option) {
        (void)mem_.write_u32(kFlags, 0xCC);
        (void)mem_.write_u32(kCount, 4);
        EXPECT_EQ(call("getsockopt", {s, level(), option, kFlags, kCount}), 0u);
        return mem_.read_u32(kFlags).value();
    }
    u32 member(u64 s, u32 option, On on, bool a_group = true) {
        std::vector<Byte> request(20, 0);
        if (v6_) {
            const u8 address[16] = {static_cast<u8>(a_group ? 0xFF : 0xFD), 0x12, 0, 0, 0, 0, 0, 0,
                                    0, 0, 0, 0, 0, 0, 0x4D, 0x4D};
            std::memcpy(request.data(), address, 16);
            const u32 index = on == On::Default ? 0 : on == On::Nobody ? 9999 : 1;
            std::memcpy(request.data() + 16, &index, 4);
        } else {
            const u8 address[4] = {static_cast<u8>(a_group ? 239 : 10), 255, 77, 77};
            const u8 interfaces[4][4] = {{0, 0, 0, 0}, {127, 0, 0, 1}, {0, 0, 0, 1}, {198, 51, 100, 1}};
            std::memcpy(request.data(), address, 4);
            std::memcpy(request.data() + 4, interfaces[static_cast<int>(on)], 4);
        }
        (void)mem_.write_bytes(kMsg, request.data(), request.size());
        return rc32(call("setsockopt", {s, level(), option, kMsg, v6_ ? 20u : 8u}));
    }
    /// A receiver bound to the wildcard address.
    u64 receiver(bool join = true) {
        const u64 s = call("socket", {family(), 2, 17});
        address(kPeer, 0, {0, 0, 0, 0}, {});
        EXPECT_EQ(call("bind", {s, kPeer, address_size()}), 0u);
        set_nb(s, 1);
        if (join) EXPECT_EQ(member(s, kJoin, On::Loopback), 0u);
        return s;
    }
    u64 sender(bool on_loopback) {
        const u64 s = on_loopback ? dgram() : call("socket", {family(), 2, 17});
        EXPECT_EQ(set(s, kTtl, 0), 0u);
        return s;
    }
    u32 send_group(u64 s, u16 port) {
        group(kPeer, port);
        return rc32(call("sendto", {s, kBuf, 5, 0, kPeer, address_size()}));
    }
    bool arrives(u64 s) { return eventually([&] { return recvfrom(s) == 5; }); }
    bool stays_empty(u64 s) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return recvfrom(s) == kFailed && wsa_error() == kWouldBlock;
    }
    void expect(u32 rc, u32 error) {
        EXPECT_EQ(rc, error == 0 ? 0u : kFailed);
        if (error != 0) EXPECT_EQ(wsa_error(), error);
    }
    void close(u64 s) { EXPECT_EQ(call("closesocket", {s}), 0u); }
};

// bound_loopback, bound_loopback_if, connected
TEST_P(Ws2MulticastTest, LeavesByTheBoundAddress) {
    both_families([&] {
        const u64 r = receiver();
        const u64 s = sender(true);
        EXPECT_EQ(send_group(s, local_port(r)), 5u);
        EXPECT_TRUE(arrives(r));
        EXPECT_EQ(get(s, kInterface), 0u);
        group(kPeer, local_port(r));
        EXPECT_EQ(call("connect", {s, kPeer, address_size()}), 0u);
        EXPECT_EQ(rc32(call("send", {s, kBuf, 5, 0})), 5u);
        EXPECT_TRUE(arrives(r));
        close(s);
        close(r);
    });
}

// if_loopback*, if_index*, if_nobody, if_reset
TEST_P(Ws2MulticastTest, InterfaceOption) {
    both_families([&] {
        const u64 r = receiver();
        const std::vector<u32> forms =
            v6_ ? std::vector<u32>{1} : std::vector<u32>{0x0100007F, 0x01000000};
        for (const u32 form : forms) {
            const u64 s = sender(false);
            EXPECT_EQ(set(s, kInterface, form), 0u);
            EXPECT_EQ(send_group(s, local_port(r)), 5u);
            EXPECT_TRUE(arrives(r));
            EXPECT_EQ(get(s, kInterface), form);
            close(s);
        }
        const u64 s = sender(false);
        expect(set(s, kInterface, v6_ ? 9999 : 0x016433C6), v6_ ? kInvalid : kNoAddress);
        EXPECT_EQ(get(s, kInterface), 0u);
        expect(set(s, kInterface, 0), 0);
        close(s);
        close(r);
    });
}

// The bound address goes before the option: back to the default changes
// nothing for a bound socket (bound_loopback).
TEST_P(Ws2MulticastTest, ResettingTheInterfaceKeepsTheBoundAddress) {
    both_families([&] {
        const u64 r = receiver();
        const u64 s = sender(true);
        EXPECT_EQ(set(s, kInterface, 0), 0u);
        EXPECT_EQ(send_group(s, local_port(r)), 5u);
        EXPECT_TRUE(arrives(r));
        close(s);
        close(r);
    });
}

// default, bound_any, join_default: a program that names no interface sends
// and joins. Which interface it is differs between machines.
TEST_P(Ws2MulticastTest, NoInterfaceNamed) {
    both_families([&] {
        const u64 r = receiver(false);
        expect(member(r, kJoin, On::Default), 0);
        const u64 s = sender(false);
        EXPECT_EQ(send_group(s, local_port(r)), 5u);
        EXPECT_TRUE(arrives(r));
        expect(member(r, kLeave, On::Default), 0);
        EXPECT_EQ(send_group(s, local_port(r)), 5u);
        EXPECT_TRUE(stays_empty(r));
        close(s);
        close(r);
    });
}

// nobody_joined, joined_index_form, after_drop and the join and drop errors
TEST_P(Ws2MulticastTest, Membership) {
    both_families([&] {
        const u64 r = receiver(false);
        const u16 port = local_port(r);
        const u64 s = sender(true);
        EXPECT_EQ(send_group(s, port), 5u);
        EXPECT_TRUE(stays_empty(r));
        expect(member(r, kJoin, On::IndexForm), 0);
        EXPECT_EQ(send_group(s, port), 5u);
        EXPECT_TRUE(arrives(r));
        expect(member(r, kLeave, On::Loopback), 0);
        EXPECT_EQ(send_group(s, port), 5u);
        EXPECT_TRUE(stays_empty(r));
        expect(member(r, kLeave, On::Loopback), kNoAddress);
        expect(member(r, kJoin, On::Loopback), 0);
        expect(member(r, kJoin, On::Loopback), kInvalid);
        expect(member(r, kJoin, On::Nobody), kNoAddress);
        expect(member(r, kLeave, On::Nobody), kNoAddress);
        EXPECT_EQ(send_group(s, port), 5u);
        EXPECT_TRUE(arrives(r));  // still a member
        expect(member(r, kLeave, On::Default), 0);
        EXPECT_EQ(send_group(s, port), 5u);
        EXPECT_TRUE(stays_empty(r));
        expect(member(r, kJoin, On::Loopback, false), kNoAddress);
        close(s);
        close(r);
    });
}

// join_unbound, bind_group
TEST_P(Ws2MulticastTest, UnboundJoinAndBindToTheGroup) {
    both_families([&] {
        const u64 s = call("socket", {family(), 2, 17});
        expect(member(s, kJoin, On::Loopback), 0);
        group(kPeer, 0);
        expect(rc32(call("bind", {s, kPeer, address_size()})), kNoAddress);
        close(s);
    });
}

INSTANTIATE_TEST_SUITE_P(BothBitness, Ws2MulticastTest, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

} // namespace
} // namespace vitreo::winapi::ws2_contract_test
