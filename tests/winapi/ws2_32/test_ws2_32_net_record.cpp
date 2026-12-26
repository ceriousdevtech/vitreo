// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_ws2_32_net_record.cpp
/// @brief The network call recorder: what a recorded call leaves in the file,
///        that recording changes no result, and that no address gets out.

#include "ws2_32_contract_fixture.hpp"

#include <winapi/networking/net_recorder.hpp>
#include <winapi/networking/ws2_32/ws2_net_record.hpp>

#include <regex>
#include <sstream>

namespace vitreo::winapi::ws2_contract_test {
namespace {

using networking::address_class;

/// A recorder on a temporary file, installed for the scope.
class ScopedRecorder {
public:
    explicit ScopedRecorder(const char* tag, u64 max_bytes = 1u << 20)
        : m_path(std::filesystem::temp_directory_path() /
                 ("vitreo-net-record-" + std::to_string(::getpid()) + "-" + tag)),
          m_recorder(m_path.string(), max_bytes) {
        networking::g_net_recorder.store(&m_recorder);
    }
    ~ScopedRecorder() {
        networking::g_net_recorder.store(nullptr);
        std::error_code ignored;
        std::filesystem::remove(m_path, ignored);
    }
    networking::NetRecorder& recorder() { return m_recorder; }
    std::string text() {
        m_recorder.flush();
        std::ifstream in(m_path);
        std::ostringstream out;
        out << in.rdbuf();
        return out.str();
    }

private:
    std::filesystem::path m_path;
    networking::NetRecorder m_recorder;
};

bool has(const std::string& text, const std::string& pattern) {
    return std::regex_search(text, std::regex(pattern));
}

sockaddr_storage v4(const char* text) {
    sockaddr_storage ss{};
    auto& in = reinterpret_cast<sockaddr_in&>(ss);
    in.sin_family = AF_INET;
    EXPECT_EQ(::inet_pton(AF_INET, text, &in.sin_addr), 1);
    return ss;
}
sockaddr_storage v6(const char* text) {
    sockaddr_storage ss{};
    auto& in = reinterpret_cast<sockaddr_in6&>(ss);
    in.sin6_family = AF_INET6;
    EXPECT_EQ(::inet_pton(AF_INET6, text, &in.sin6_addr), 1);
    return ss;
}

// RFC 1122 / 1918 / 3927 / 5771 / 6598 and RFC 4291 / 4193 ranges.
TEST(NetRecorderTest, AddressesAreReducedToTheirClass) {
    EXPECT_STREQ(address_class(v4("0.0.0.0")), "any");
    EXPECT_STREQ(address_class(v4("127.0.0.1")), "loopback");
    EXPECT_STREQ(address_class(v4("255.255.255.255")), "broadcast");
    EXPECT_STREQ(address_class(v4("239.255.255.250")), "multicast");
    EXPECT_STREQ(address_class(v4("169.254.1.1")), "linklocal");
    EXPECT_STREQ(address_class(v4("172.16.0.1")), "private");
    EXPECT_STREQ(address_class(v4("172.32.0.1")), "public");
    EXPECT_STREQ(address_class(v4("100.64.0.1")), "private");
    EXPECT_STREQ(address_class(v4("100.128.0.1")), "public");
    EXPECT_STREQ(address_class(v4("192.0.2.1")), "public");
    EXPECT_STREQ(address_class(v6("::")), "any");
    EXPECT_STREQ(address_class(v6("::1")), "loopback");
    EXPECT_STREQ(address_class(v6("fe80::1")), "linklocal");
    EXPECT_STREQ(address_class(v6("fd00::1")), "private");
    EXPECT_STREQ(address_class(v6("ff02::1")), "multicast");
    EXPECT_STREQ(address_class(v6("::ffff:127.0.0.1")), "loopback");
    EXPECT_STREQ(address_class(v6("2001:db8::1")), "public");
    EXPECT_STREQ(address_class(sockaddr_storage{}), "none");
}

TEST(NetRecorderTest, StopsAtItsSizeLimit) {
    ScopedRecorder scope("limit", 400);
    networking::NetRecord record;
    record.call = "x";
    record.every = true;
    for (int i = 0; i < 100; ++i) scope.recorder().add(record);
    const std::string text = scope.text();
    EXPECT_LT(text.size(), 500u);
    EXPECT_TRUE(has(text, "size limit reached"));
}

TEST_P(Ws2ContractTest, RecorderDescribesADatagramSocket) {
    ScopedRecorder scope(is64() ? "udp64" : "udp32");
    record_socket_calls(exp_, mgr_, scope.recorder());
    startup();

    const u64 a = bound(2, 17);
    const u64 b = bound(2, 17);
    const u16 port_a = port_of(a);
    const u16 port_b = port_of(b);
    set_nb(b, 1);
    (void)mem_.write_u32(kData + 0x500, 1);
    ASSERT_EQ(call("setsockopt", {a, 0xFFFF, 0x20, kData + 0x500, 4}), 0u);  // SO_BROADCAST

    // recvfrom on an empty nonblocking socket, then with a datagram.
    (void)mem_.write_u32(kData + 0x600, 16);
    EXPECT_EQ(rc32(call("recvfrom", {b, kData, 64, 0, kData + 0x610, kData + 0x600})), ~0u);
    EXPECT_EQ(wsa_error(), 10035u);
    loop4(kData + 0x700, port_b);
    EXPECT_EQ(call("sendto", {a, kData + 0x100, 5, 0, kData + 0x700, 16}), 5u);
    u32 received = ~0u;
    for (int i = 0; i < 200 && received == ~0u; ++i) {
        (void)mem_.write_u32(kData + 0x600, 16);
        received = rc32(call("recvfrom", {b, kData, 64, 0, kData + 0x610, kData + 0x600}));
        if (received == ~0u) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_EQ(received, 5u);
    EXPECT_EQ(call("closesocket", {b}), 0u);

    const std::string text = scope.text();
    const std::string from = " port=" + std::to_string(port_a) + " loopback";
    const std::string to = " port=" + std::to_string(port_b) + " loopback";
    EXPECT_TRUE(has(text, "socket sock=0x[0-9a-f]+ udp .*-> ok.*\\[af=2 type=2 protocol=17\\]")) << text;
    EXPECT_TRUE(has(text, "bind sock=0x[0-9a-f]+ udp lport=0 loopback -> ok")) << text;
    EXPECT_FALSE(has(text, "(sendto|recvfrom|closesocket)[^\n]* lport=")) << "only bind names a local port\n" << text;
    EXPECT_TRUE(has(text, "ioctlsocket\\(0x8004667e\\) .*value=0x1")) << text;
    EXPECT_TRUE(has(text, "setsockopt\\(0xffff,0x20\\) .*value=0x1")) << text;
    EXPECT_TRUE(has(text, "sendto sock=0x[0-9a-f]+ udp" + to + " -> ok bytes=5")) << text;
    EXPECT_TRUE(has(text, "recvfrom sock=0x[0-9a-f]+ udp -> FAIL err=10035")) << text;
    EXPECT_TRUE(has(text, "recvfrom sock=0x[0-9a-f]+ udp" + from + " -> ok bytes=5")) << text;
    EXPECT_TRUE(has(text, "\\+ sendto .*" + to + " -> ok n=1 bytes=5 largest=5")) << text;
    EXPECT_TRUE(has(text, "closesocket sock=0x[0-9a-f]+ udp .*-> ok")) << text;
    // No address in any spelling.
    EXPECT_FALSE(has(text, "[0-9]+\\.[0-9]+\\.[0-9]+\\.[0-9]+")) << text;
}

TEST_P(Ws2ContractTest, RecorderDescribesConnectSelectAndErrors) {
    ScopedRecorder scope(is64() ? "tcp64" : "tcp32");
    record_socket_calls(exp_, mgr_, scope.recorder());
    startup();
    u64 c = 0;
    u64 a = 0;
    tcp_pair(&c, &a);

    // select(read) on an idle connection times out.
    const u32 slot = is64() ? 8 : 4;
    (void)mem_.write_u32(kData + 0x900, 1);
    if (is64()) (void)mem_.write_u64(kData + 0x900 + slot, c);
    else (void)mem_.write_u32(kData + 0x900 + slot, rc32(c));
    (void)mem_.write_u32(kData + 0xA00, 0);
    (void)mem_.write_u32(kData + 0xA04, 1000);
    EXPECT_EQ(call("select", {0, kData + 0x900, 0, 0, kData + 0xA00}), 0u);
    EXPECT_EQ(call("shutdown", {a, 1}), 0u);
    EXPECT_EQ(rc32(call("send", {a, kData, 4, 0})), ~0u);
    EXPECT_EQ(wsa_error(), 10058u);  // WSAESHUTDOWN reaches the caller unchanged

    const std::string text = scope.text();
    EXPECT_TRUE(has(text, "connect sock=0x[0-9a-f]+ tcp .*port=[0-9]+ loopback -> ok")) << text;
    EXPECT_TRUE(has(text, "accept sock=0x[0-9a-f]+ tcp .*port=[0-9]+ loopback -> ok.*listener=0x")) << text;
    EXPECT_TRUE(has(text, "select -> timeout .*read=1 write=- except=- timeout=0\\.001000s")) << text;
    EXPECT_TRUE(has(text, "shutdown sock=0x[0-9a-f]+ tcp .*arg=1")) << text;
    EXPECT_TRUE(has(text, "send sock=0x[0-9a-f]+ tcp .*-> FAIL err=10058")) << text;
    EXPECT_FALSE(has(text, "[0-9]+\\.[0-9]+\\.[0-9]+\\.[0-9]+")) << text;
}

TEST_P(Ws2ContractTest, RecorderNamesTheCallAPendingReceiveCameFrom) {
    ScopedRecorder scope(is64() ? "ov64" : "ov32");
    record_socket_calls(exp_, mgr_, scope.recorder());
    startup();
    std::atomic<bool> completed{false};
    mgr_.set_overlapped_completion_callback(
        [&](Handle, u32, GuestAddr, bool, u32, u32, bool) { completed.store(true); });
    const u64 a = bound(2, 17);
    const u64 b = bound(2, 17);
    const u16 port_a = port_of(a);

    const GuestAddr buffers = kData + 0xB00;
    (void)mem_.write_u32(buffers, 64);
    if (is64()) (void)mem_.write_u64(buffers + 8, kData + 0xC00);
    else (void)mem_.write_u32(buffers + 4, kData + 0xC00);
    (void)mem_.write_u32(kData + 0xD00, 0);
    (void)mem_.write_u32(kData + 0xD10, 16);
    EXPECT_EQ(rc32(call("WSARecvFrom", {b, buffers, 1, 0, kData + 0xD00, kData + 0xD20, kData + 0xD10,
                                        kData + 0xE00, 0})),
              ~0u);
    EXPECT_EQ(wsa_error(), 997u);
    loop4(kData + 0x700, port_of(b));
    EXPECT_EQ(call("sendto", {a, kData, 7, 0, kData + 0x700, 16}), 7u);
    for (int i = 0; i < 400 && !completed.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_TRUE(completed.load());
    mgr_.clear_overlapped_completion_callback();

    const std::string text = scope.text();
    EXPECT_TRUE(has(text, "WSARecvFrom sock=0x[0-9a-f]+ udp .*-> pending err=997")) << text;
    EXPECT_TRUE(has(text, "complete WSARecvFrom sock=0x[0-9a-f]+ udp port=" + std::to_string(port_a) +
                              " loopback -> ok bytes=7"))
        << text;
}

}  // namespace
}  // namespace vitreo::winapi::ws2_contract_test
