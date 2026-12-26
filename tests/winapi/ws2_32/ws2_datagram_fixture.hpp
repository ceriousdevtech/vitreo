#pragma once

/// @file ws2_datagram_fixture.hpp
/// @brief UDP sockets for the tests pinned to the ws2_udp_*_probe.expected
///        files (x64) and their .x86 twins. Tests run over IPv4 and IPv6
///        loopback.

#include "ws2_32_contract_fixture.hpp"

#include <atomic>
#include <chrono>
#include <functional>
#include <thread>

namespace vitreo::winapi::ws2_contract_test {

inline constexpr u32 kFailed = 0xFFFFFFFFu;
inline constexpr u32 kReset = 10054, kWouldBlock = 10035, kFault = 10014, kInvalid = 10022;
inline constexpr u32 kPending = 997;
inline constexpr u32 kPortUnreachable = 0xC000023F;
inline constexpr u32 kConnreset = 0x9800000C, kNetreset = 0x9800000F;

inline constexpr GuestAddr kBuf = kData + 0x100;
inline constexpr GuestAddr kFrom = kData + 0x200;
inline constexpr GuestAddr kFromLen = kData + 0x280;
inline constexpr GuestAddr kCount = kData + 0x284;
inline constexpr GuestAddr kFlags = kData + 0x288;
inline constexpr GuestAddr kWsabuf = kData + 0x290;
inline constexpr GuestAddr kOv = kData + 0x300;
inline constexpr GuestAddr kOv2 = kData + 0x340;
inline constexpr GuestAddr kPeer = kData + 0x400;
inline constexpr GuestAddr kMsg = kData + 0x480;
inline constexpr GuestAddr kSet = kData + 0x500;

class Ws2DatagramTest : public Ws2ContractTest {
protected:
    /// Run the body on fresh Winsock sockets of each address family.
    void both_families(const std::function<void()>& body) {
        startup();
        for (const bool six : {false, true}) {
            SCOPED_TRACE(six ? "IPv6" : "IPv4");
            v6_ = six;
            body();
        }
    }
    [[nodiscard]] u32 address_size() const { return v6_ ? 28 : 16; }
    [[nodiscard]] u32 family() const { return v6_ ? 23 : 2; }

    void loopback(GuestAddr at, u16 port) {
        if (!v6_) return loop4(at, port);
        std::vector<Byte> zero(28, 0);
        zero[8 + 15] = 1;  // ::1
        (void)mem_.write_bytes(at, zero.data(), zero.size());
        (void)mem_.write_u16(at, 23);
        (void)mem_.write_u16(at + 2, htons(port));
    }
    /// A nonblocking UDP socket on a loopback port.
    u64 dgram(bool nonblocking = true) {
        const u64 s = call("socket", {family(), 2, 17});
        loopback(kScratch + 0x80, 0);
        EXPECT_EQ(call("bind", {s, kScratch + 0x80, address_size()}), 0u);
        if (nonblocking) set_nb(s, 1);
        return s;
    }
    u16 local_port(u64 s) {
        (void)mem_.write_u32(kScratch + 0x40, 28);
        EXPECT_EQ(call("getsockname", {s, kScratch, kScratch + 0x40}), 0u);
        return ntohs(mem_.read_u16(kScratch + 2).value());
    }
    /// A port that nobody listens on.
    u16 dead_port() {
        const u64 s = dgram();
        const u16 port = local_port(s);
        (void)call("closesocket", {s});
        return port;
    }
    /// The same address for a host call.
    socklen_t host_loopback(sockaddr_storage& out, u16 port) const {
        if (v6_) {
            auto* in6 = reinterpret_cast<sockaddr_in6*>(&out);
            in6->sin6_family = AF_INET6;
            in6->sin6_port = htons(port);
            in6->sin6_addr = in6addr_loopback;
            return sizeof(*in6);
        }
        auto* in = reinterpret_cast<sockaddr_in*>(&out);
        in->sin_family = AF_INET;
        in->sin_port = htons(port);
        in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return sizeof(*in);
    }
    /// macOS does not answer the same undeliverable datagram twice within
    /// 100 ms unless it answered another one in between. Let it do so before
    /// each datagram whose answer a test waits for.
    void answer_again() {
        const int fd = ::socket(v6_ ? AF_INET6 : AF_INET, SOCK_DGRAM, 0);
        sockaddr_storage at{};
        socklen_t length = host_loopback(at, 0);
        (void)::bind(fd, reinterpret_cast<sockaddr*>(&at), length);
        (void)::getsockname(fd, reinterpret_cast<sockaddr*>(&at), &length);
        const int from = ::socket(v6_ ? AF_INET6 : AF_INET, SOCK_DGRAM, 0);
        ::close(fd);
        (void)::sendto(from, "x", 1, 0, reinterpret_cast<sockaddr*>(&at), length);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ::close(from);
    }
    u32 send_to(u64 s, u16 port, u32 bytes) {
        answer_again();
        loopback(kPeer, port);
        return rc32(call("sendto", {s, kBuf, bytes, 0, kPeer, address_size()}));
    }
    static bool eventually(const std::function<bool()>& condition) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!condition()) {
            if (std::chrono::steady_clock::now() > end) return false;
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        return true;
    }
    bool reports(u64 s, u32 count) {
        return eventually([&] {
            return mgr_.datagram_errors().pending(static_cast<u32>(s)) == count;
        });
    }
    /// Send to a dead port and wait until the report is there.
    void undeliverable(u64 s, u16 port) {
        const u32 before = mgr_.datagram_errors().pending(static_cast<u32>(s));
        ASSERT_EQ(send_to(s, port, 1), 1u);
        ASSERT_TRUE(reports(s, before + 1));
    }
    u32 recv(u64 s, u32 bytes = 64, u32 flags = 0) {
        return rc32(call("recv", {s, kBuf, bytes, flags}));
    }
    void expect_recv_error(const char* line, u64 s, u32 error) {
        SCOPED_TRACE(line);
        EXPECT_EQ(recv(s), kFailed);
        EXPECT_EQ(wsa_error(), error);
    }
    u32 recvfrom(u64 s, u32 flags = 0) {
        (void)mem_.write_u16(kFrom, 0xFFFF);
        (void)mem_.write_u32(kFromLen, 128);
        (void)mem_.write_u8(kBuf, 0xCC);
        return rc32(call("recvfrom", {s, kBuf, 64, flags, kFrom, kFromLen}));
    }
    void expect_from(u16 port) {
        EXPECT_EQ(mem_.read_u32(kFromLen).value(), address_size());
        EXPECT_EQ(mem_.read_u16(kFrom).value(), family());
        EXPECT_EQ(ntohs(mem_.read_u16(kFrom + 2).value()), port);
    }
    void put_ptr(GuestAddr at, u64 value) {
        if (is64()) (void)mem_.write_u64(at, value);
        else (void)mem_.write_u32(at, static_cast<u32>(value));
    }
    void wsabuf(u32 bytes) {
        (void)mem_.write_u32(kWsabuf, bytes);
        put_ptr(kWsabuf + (is64() ? 8 : 4), kBuf);
        (void)mem_.write_u32(kCount, 57005);
        (void)mem_.write_u32(kFlags, 0);
    }
    Handle overlapped(GuestAddr ov = kOv) {
        (void)mem_.write_bytes(ov, std::vector<Byte>(32, 0).data(), 32);
        const Handle event = sync_->create_event(true, false, "");
        put_ptr(ov + (is64() ? 24 : 16), event);
        return event;
    }
    bool signaled(Handle event, u32 ms = 2000) {
        return sync_->wait_for_single_object(event, ms) == WAIT_OBJECT_0;
    }
    u32 internal(GuestAddr ov = kOv) { return static_cast<u32>(ptr(ov)); }
    u32 internal_high(GuestAddr ov = kOv) {
        return static_cast<u32>(ptr(ov + (is64() ? 8 : 4)));
    }
    u32 wsarecv(u64 s, GuestAddr ov = 0, GuestAddr routine = 0) {
        return rc32(call("WSARecv", {s, kWsabuf, 1, kCount, kFlags, ov, routine}));
    }
    u32 wsarecvfrom(u64 s, GuestAddr ov = 0) {
        (void)mem_.write_u32(kFromLen, 128);
        (void)mem_.write_u16(kFrom, 0xFFFF);
        return rc32(call("WSARecvFrom", {s, kWsabuf, 1, kCount, kFlags, kFrom, kFromLen, ov, 0}));
    }
    u32 count() { return mem_.read_u32(kCount).value(); }
    u32 fionread(u64 s) {
        (void)mem_.write_u32(kCount, 57005);
        EXPECT_EQ(call("ioctlsocket", {s, 0x4004667F, kCount}), 0u);
        return count();
    }
    u32 control(u64 s, u32 code, u32 value, u32 bytes, bool null = false) {
        (void)mem_.write_u32(kBuf, value);
        (void)mem_.write_u32(kBuf + 4, 0);
        (void)mem_.write_u32(kCount, 57005);
        return rc32(call("WSAIoctl", {s, code, null ? 0 : kBuf, bytes, 0, 0, kCount, 0, 0}));
    }
    u32 connect_to(u64 s, u16 port) {
        loopback(kPeer, port);
        return rc32(call("connect", {s, kPeer, address_size()}));
    }
    u32 send(u64 s, u32 bytes) {
        answer_again();
        return rc32(call("send", {s, kBuf, bytes, 0}));
    }

    bool v6_ = false;
};

}  // namespace vitreo::winapi::ws2_contract_test
