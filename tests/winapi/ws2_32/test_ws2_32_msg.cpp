/// @file test_ws2_32_msg.cpp
/// @brief WSASendMsg / WSARecvMsg / WSASendTo / WSARecvFrom overlapped and
///        control-data contracts, and WSAGetOverlappedResult.
///
/// Every expected value is copied from tools/oracle_probe/ws2_msg_probe
/// (.expected / .x86.expected) or ws2_ovres_probe (.expected / .x86.expected),
/// measured on Windows -- never from running Vitreo. Line names in the comments
/// are the probe's keys. Sockets are real loopback sockets. The few cases no
/// probe records yet say so where they are tested.

#include <gtest/gtest.h>

#include <vitreo/common.hpp>
#include <winapi/networking/ws2_32/ws2_32.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/system/ntdll/sync/sync.hpp>
#include <winapi/system/ntdll/heap/heap.hpp>
#include <winapi/system/ntdll/vm/memory.hpp>
#include <winapi/core/marshaler.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/cpu/state/cpu_state.hpp>

#include <arpa/inet.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>
#include <mach/mach.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <netinet/in.h>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr GuestAddr kStackBase = 0x80000;
constexpr GuestAddr kStackSize = 0x10000;
constexpr GuestAddr kData = 0x200000;
constexpr GuestAddr kDataSize = 0x100000;

constexpr u64 kSocketError = 0xFFFFFFFFu;

unsigned host_thread_count() {
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) return 0;
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        (void)mach_port_deallocate(mach_task_self(), threads[i]);
    }
    (void)vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads),
                        count * sizeof(thread_act_t));
    return count;
}

double process_cpu_seconds() {
    rusage usage{};
    (void)::getrusage(RUSAGE_SELF, &usage);
    auto seconds = [](const timeval& tv) { return tv.tv_sec + tv.tv_usec / 1e6; };
    return seconds(usage.ru_utime) + seconds(usage.ru_stime);
}

class Ws2MsgContractTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        ASSERT_TRUE(mem_.map_region(kStackBase, kStackSize, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(mem_.map_region(kData, kDataSize, MemoryProtection::ReadWrite).is_ok());
        handles_ = std::make_unique<HandleTable>();
        sync_ = std::make_unique<SyncManager>(*handles_);
        mgr_.set_sync_manager(sync_.get());
        mgr_.set_memory(&mem_);
        vmm_ = std::make_unique<VirtualMemoryManager>(mem_);
        heap_ = std::make_unique<HeapManager>(*vmm_, mem_, *handles_);
        mgr_.set_heap_manager(heap_.get());
        if (is64()) cpu_.init_long_mode();
        else cpu_.init_protected_mode();
        cpu_.set_sp(kStackBase + kStackSize - 0x200);
        exp_ = create_ws2_thunks(mgr_);
        ASSERT_EQ(call("WSAStartup", {0x0202, kData + 0xF0000}), 0u);
    }

    void TearDown() override {
        mgr_.shutdown_all_sockets();
        sync_.reset();
        handles_.reset();
    }

    [[nodiscard]] bool is64() const { return GetParam(); }
    [[nodiscard]] u32 ptr_size() const { return is64() ? 8u : 4u; }

    u64 call(const std::string& name, std::initializer_list<u64> args) {
        const ExportEntry* entry = nullptr;
        for (const auto& e : exp_.entries) {
            if (e.name == name) { entry = &e; break; }
        }
        if (entry == nullptr) {
            ADD_FAILURE() << "missing export " << name;
            return 0;
        }
        const u64 saved_sp = cpu_.sp();
        const std::vector<u64> a(args);
        if (is64()) {
            const u64 frame = 0x28 + 8 * (a.size() > 4 ? a.size() - 4 : 0);
            const u64 sp = (saved_sp - frame - 0x40) & ~u64{0xF};
            cpu_.set_sp(sp);
            (void)mem_.write_u64(sp, 0xDEADBEEF);
            u64* regs[4] = {&cpu_.gpr.rcx, &cpu_.gpr.rdx, &cpu_.gpr.r8, &cpu_.gpr.r9};
            for (usize i = 0; i < a.size(); ++i) {
                if (i < 4) *regs[i] = a[i];
                else (void)mem_.write_u64(sp + 0x28 + 8 * (i - 4), a[i]);
            }
        } else {
            const u64 sp = saved_sp - 4 - 4 * a.size();
            cpu_.set_sp(sp);
            (void)mem_.write_u32(static_cast<GuestAddr>(sp), 0xDEADBEEF);
            for (usize i = 0; i < a.size(); ++i) {
                (void)mem_.write_u32(static_cast<GuestAddr>(sp + 4 + 4 * i),
                                     static_cast<u32>(a[i]));
            }
        }
        Marshaler m(mem_);
        m.attach_cpu(cpu_);
        cpu_.gpr.rax = 0x5A5A5A5A5A5A5A5Aull;
        entry->handler(m);
        cpu_.set_sp(saved_sp);
        return is64() ? cpu_.gpr.rax : (cpu_.gpr.rax & 0xFFFFFFFFull);
    }

    u32 wsa_error() { return static_cast<u32>(call("WSAGetLastError", {})); }

    void put_ptr(GuestAddr at, u64 v) {
        if (is64()) (void)mem_.write_u64(at, v);
        else (void)mem_.write_u32(at, static_cast<u32>(v));
    }
    [[nodiscard]] u64 get_ptr(GuestAddr at) {
        return is64() ? mem_.read_u64(at).value() : mem_.read_u32(at).value();
    }

    /// A UDP socket bound to 127.0.0.1; *sa_out receives its sockaddr_in.
    u64 udp_bound(GuestAddr sa_out) {
        const u64 s = call("socket", {2, 2, 17});
        EXPECT_NE(static_cast<u32>(s), 0xFFFFFFFFu);
        (void)mem_.write_u16(sa_out, 2);
        (void)mem_.write_u16(sa_out + 2, 0);
        (void)mem_.write_u32(sa_out + 4, htonl(INADDR_LOOPBACK));
        (void)mem_.write_u64(sa_out + 8, 0);
        EXPECT_EQ(call("bind", {s, sa_out, 16}), 0u);
        (void)mem_.write_u32(kData + 0xE0000, 16);
        EXPECT_EQ(call("getsockname", {s, sa_out, kData + 0xE0000}), 0u);
        return s;
    }
    void set_nonblocking(u64 s) {
        (void)mem_.write_u32(kData + 0xE0010, 1);
        ASSERT_EQ(call("ioctlsocket", {s, 0x8004667E, kData + 0xE0010}), 0u);
    }
    u64 setopt(u64 s, u32 level, u32 opt, u32 value, u32 len = 4) {
        (void)mem_.write_u32(kData + 0xE0020, value);
        return call("setsockopt", {s, level, opt, kData + 0xE0020, len});
    }

    // WSAMSG: name@0 namelen@P lpBuffers@2P dwBufferCount@3P Control.len@4P
    // Control.buf@5P dwFlags@6P (ws2def.h; wsamsg=56 on x64, 28 on x86).
    [[nodiscard]] u32 off(u32 slot) const { return slot * ptr_size(); }
    void build_msg(GuestAddr msg, GuestAddr name, u32 namelen, GuestAddr wsabuf,
                   u32 count, GuestAddr control, u32 control_len, u32 flags = 0) {
        put_ptr(msg + off(0), name);
        (void)mem_.write_u32(msg + off(1), namelen);
        put_ptr(msg + off(2), wsabuf);
        (void)mem_.write_u32(msg + off(3), count);
        (void)mem_.write_u32(msg + off(4), control_len);
        put_ptr(msg + off(5), control);
        (void)mem_.write_u32(msg + off(6), flags);
    }
    void build_wsabuf(GuestAddr wsabuf, GuestAddr data, u32 len) {
        (void)mem_.write_u32(wsabuf, len);
        put_ptr(wsabuf + ptr_size(), data);
    }
    // WSACMSGHDR: SIZE_T cmsg_len; INT level; INT type; data at 16 (x64) / 12.
    [[nodiscard]] u32 cmsg_hdr() const { return is64() ? 16u : 12u; }
    [[nodiscard]] u32 cmsg_space_int() const { return is64() ? 24u : 16u; }
    void put_int_cmsg(GuestAddr at, i32 level, i32 type, i32 value) {
        put_ptr(at, cmsg_hdr() + 4u);
        (void)mem_.write_u32(at + ptr_size(), static_cast<u32>(level));
        (void)mem_.write_u32(at + ptr_size() + 4, static_cast<u32>(type));
        (void)mem_.write_u32(at + cmsg_hdr(), static_cast<u32>(value));
    }
    struct Cmsg { u64 len; i32 level; i32 type; u32 value; };
    Cmsg read_cmsg(GuestAddr at) {
        Cmsg c{};
        c.len = get_ptr(at);
        c.level = static_cast<i32>(mem_.read_u32(at + ptr_size()).value());
        c.type = static_cast<i32>(mem_.read_u32(at + ptr_size() + 4).value());
        c.value = mem_.read_u32(at + cmsg_hdr()).value();
        return c;
    }

    /// WSASendMsg of `n` bytes to `to` with one INT control message
    /// (type < 0: none). Returns the call's return value.
    u64 send_msg(u64 s, GuestAddr to, u32 n, i32 level, i32 type, i32 value,
                 u32 flags = 0, GuestAddr sent = kData + 0xD0000) {
        const GuestAddr base = kData + 0xC0000;
        for (u32 i = 0; i < n; ++i) (void)mem_.write_u8(base + 0x400 + i, static_cast<u8>(i));
        build_wsabuf(base + 0x100, base + 0x400, n);
        u32 control_len = 0;
        if (type >= 0) {
            put_int_cmsg(base + 0x200, level, type, value);
            control_len = cmsg_space_int();
        }
        build_msg(base, to, to != 0 ? 16u : 0u, base + 0x100, 1,
                  type >= 0 ? base + 0x200 : 0, control_len);
        return call("WSASendMsg", {s, base, flags, sent, 0, 0});
    }

    /// WSARecvMsg into a `cap`-byte buffer with a `ctl`-byte control block.
    struct RecvOut {
        u64 rc; u32 err; u32 got; u32 flags; u32 control_len; GuestAddr control;
    };
    RecvOut recv_msg(u64 s, u32 cap, u32 ctl) {
        const GuestAddr base = kData + 0xB0000;
        (void)mem_.write_bytes(base + 0x200, std::vector<Byte>(128, 0xAB).data(), 128);
        build_wsabuf(base + 0x100, base + 0x400, cap);
        build_msg(base, base + 0x80, 128, base + 0x100, 1, ctl != 0 ? base + 0x200 : 0, ctl);
        (void)mem_.write_u32(base + 0x300, 0xFFFF);
        RecvOut out{};
        out.rc = call("WSARecvMsg", {s, base, base + 0x300, 0, 0});
        out.err = out.rc == 0 ? 0u : wsa_error();
        out.got = mem_.read_u32(base + 0x300).value();
        out.flags = mem_.read_u32(base + off(6)).value();
        out.control_len = mem_.read_u32(base + off(4)).value();
        out.control = base + 0x200;
        return out;
    }

    static void settle() { std::this_thread::sleep_for(std::chrono::milliseconds(50)); }

    /// A guest TCP socket connected to a host socket; *peer receives the
    /// host end.
    u64 tcp_connected(int* peer) {
        const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in host{};
        host.sin_family = AF_INET;
        host.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(host);
        EXPECT_EQ(::bind(listener, reinterpret_cast<sockaddr*>(&host), sizeof(host)), 0);
        EXPECT_EQ(::getsockname(listener, reinterpret_cast<sockaddr*>(&host), &len), 0);
        EXPECT_EQ(::listen(listener, 1), 0);
        const u64 s = call("socket", {2, 1, 6});
        const GuestAddr sa = kData + 0xE0100;
        (void)mem_.write_u16(sa, 2);
        (void)mem_.write_u16(sa + 2, host.sin_port);
        (void)mem_.write_u32(sa + 4, host.sin_addr.s_addr);
        (void)mem_.write_u64(sa + 8, 0);
        EXPECT_EQ(call("connect", {s, sa, 16}), 0u);
        *peer = ::accept(listener, nullptr, nullptr);
        ::close(listener);
        return s;
    }

    /// A pending WSARecv of @p len bytes into @p ov's slot (WSABUF at +0x20,
    /// data at +0x38), with hEvent @p event.
    void post_recv(u64 s, GuestAddr ov, u32 len, u64 event) {
        for (u32 b = 0; b < 0x20; b += 4) (void)mem_.write_u32(ov + b, 0);
        put_ptr(ov + (is64() ? 24u : 16u), event);
        build_wsabuf(ov + 0x20, ov + 0x38, len);
        (void)mem_.write_u32(kData + 0xE0200, 0);
        EXPECT_EQ(call("WSARecv", {s, ov + 0x20, 1, kData + 0xE0204, kData + 0xE0200, ov, 0}),
                  kSocketError);
        EXPECT_EQ(wsa_error(), 997u);
    }

    /// WSAWaitForMultipleEvents on one event.
    u64 wait_event(u64 event, u32 ms) {
        put_ptr(kData + 0xE0300, event);
        return call("WSAWaitForMultipleEvents", {1, kData + 0xE0300, 1, ms, 0});
    }

    /// An overlapped WSASend of @p len bytes of @p fill at @p data, with
    /// @p ov's slot (WSABUF at +0x20) and hEvent @p event. Returns the call's
    /// result.
    u64 post_send(u64 s, GuestAddr ov, GuestAddr data, u32 len, u8 fill, u64 event) {
        for (u32 b = 0; b < 0x20; b += 4) (void)mem_.write_u32(ov + b, 0);
        put_ptr(ov + (is64() ? 24u : 16u), event);
        const std::vector<Byte> bytes(len, fill);
        (void)mem_.write_bytes(data, bytes.data(), len);
        build_wsabuf(ov + 0x20, data, len);
        return call("WSASend", {s, ov + 0x20, 1, kData + 0xE0204, 0, ov, 0});
    }

    /// Shrink the buffers between guest socket @p s and its host peer and
    /// fill them from the host side, so the next send on @p s pends. Returns
    /// the number of 0xEE filler bytes queued ahead of it. Loopback window
    /// updates and delayed ACKs can free space well after a send would
    /// block, so the buffer must stay full across several settles.
    size_t fill_send_buffer(u64 s, int peer) {
        const int fd = mgr_.get_native_fd(static_cast<u32>(s));
        const int small = 4096;
        EXPECT_EQ(::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)), 0);
        EXPECT_EQ(::setsockopt(peer, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small)), 0);
        const std::vector<char> chunk(4096, '\xEE');
        size_t total = 0;
        int quiet = 0;
        while (quiet < 4) {
            size_t pass = 0;
            ssize_t n = 0;
            while ((n = ::send(fd, chunk.data(), chunk.size(), MSG_DONTWAIT)) > 0) {
                pass += static_cast<size_t>(n);
            }
            while ((n = ::send(fd, chunk.data(), 1, MSG_DONTWAIT)) > 0) {
                pass += static_cast<size_t>(n);
            }
            total += pass;
            quiet = pass == 0 ? quiet + 1 : 0;
            settle();
        }
        return total;
    }

    /// Read exactly @p n bytes from host socket @p fd (empty on timeout or
    /// close).
    static std::vector<u8> read_exactly(int fd, size_t n) {
        const timeval timeout{5, 0};
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        std::vector<u8> out(n);
        size_t got = 0;
        while (got < n) {
            const ssize_t r = ::recv(fd, out.data() + got, n - got, 0);
            if (r <= 0) return {};
            got += static_cast<size_t>(r);
        }
        return out;
    }

    /// A host TCP socket listening on 127.0.0.1, with its sockaddr_in written
    /// as a Windows SOCKADDR_IN at @p sa.
    int host_listener(GuestAddr sa) {
        const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in host{};
        host.sin_family = AF_INET;
        host.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(host);
        EXPECT_EQ(::bind(listener, reinterpret_cast<sockaddr*>(&host), sizeof(host)), 0);
        EXPECT_EQ(::getsockname(listener, reinterpret_cast<sockaddr*>(&host), &len), 0);
        EXPECT_EQ(::listen(listener, 4), 0);
        (void)mem_.write_u16(sa, 2);
        (void)mem_.write_u16(sa + 2, host.sin_port);
        (void)mem_.write_u32(sa + 4, host.sin_addr.s_addr);
        (void)mem_.write_u64(sa + 8, 0);
        return listener;
    }

    /// A guest TCP socket listening on 127.0.0.1; *port receives its port
    /// in network order.
    u64 guest_listener(in_port_t* port) {
        const u64 l = call("socket", {2, 1, 6});
        const GuestAddr sa = kData + 0x10;
        (void)mem_.write_u16(sa, 2);
        (void)mem_.write_u16(sa + 2, 0);
        (void)mem_.write_u32(sa + 4, htonl(INADDR_LOOPBACK));
        (void)mem_.write_u64(sa + 8, 0);
        EXPECT_EQ(call("bind", {l, sa, 16}), 0u);
        (void)mem_.write_u32(kData + 0xE0000, 16);
        EXPECT_EQ(call("getsockname", {l, sa, kData + 0xE0000}), 0u);
        EXPECT_EQ(call("listen", {l, 4}), 0u);
        *port = static_cast<in_port_t>(mem_.read_u16(sa + 2).value());
        return l;
    }

    /// A guest TCP socket bound to 127.0.0.1, as ConnectEx requires (Learn
    /// ConnectEx: the socket must be bound).
    u64 bound_tcp() {
        const u64 s = call("socket", {2, 1, 6});
        const GuestAddr sa = kData + 0x40;
        (void)mem_.write_u16(sa, 2);
        (void)mem_.write_u16(sa + 2, 0);
        (void)mem_.write_u32(sa + 4, htonl(INADDR_LOOPBACK));
        (void)mem_.write_u64(sa + 8, 0);
        EXPECT_EQ(call("bind", {s, sa, 16}), 0u);
        return s;
    }

    /// A host TCP socket connected to 127.0.0.1:@p port.
    static int host_connect(in_port_t port) {
        const int client = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in host{};
        host.sin_family = AF_INET;
        host.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        host.sin_port = port;
        EXPECT_EQ(::connect(client, reinterpret_cast<sockaddr*>(&host), sizeof(host)), 0);
        return client;
    }

    /// A pending AcceptEx on @p l into @p acc: @p ov's slot holds the
    /// OVERLAPPED (hEvent @p event), the output buffer at +0x100 and the
    /// byte count at +0x80.
    void post_accept(u64 l, u64 acc, GuestAddr ov, u32 recv_len, u64 event) {
        for (u32 i = 0; i < 4 * ptr_size(); i += 4) (void)mem_.write_u32(ov + i, 0);
        put_ptr(ov + (is64() ? 24u : 16u), event);
        EXPECT_EQ(call("AcceptEx", {l, acc, ov + 0x100, recv_len, 32, 32, ov + 0x80, ov}), 0u);
        EXPECT_EQ(wsa_error(), 997u);
    }

    GuestMemory mem_;
    cpu::CpuState cpu_;
    std::unique_ptr<HandleTable> handles_;
    std::unique_ptr<SyncManager> sync_;
    std::unique_ptr<VirtualMemoryManager> vmm_;
    std::unique_ptr<HeapManager> heap_;
    Ws2Manager mgr_;
    DllExports exp_;
};

// ws2_msg_probe v4_send_ecn1 / v4_recv_tos_ecn1: IP_RECVTOS delivers the TOS
// byte as IPPROTO_IP/IP_TOS (3), an INT, in a WSACMSGHDR whose length is the
// header plus 4 and whose space is 24 (x64) / 16 (x86); the ECN codepoint
// sent with IP_ECN (50) is that byte.
TEST_P(Ws2MsgContractTest, SendMsgEcnArrivesAsIpTosControlMessage) {
    const GuestAddr ra = kData + 0x10, sa = kData + 0x40;
    const u64 r = udp_bound(ra);
    const u64 s = udp_bound(sa);
    set_nonblocking(r);
    ASSERT_EQ(setopt(r, 0, 40, 1), 0u);  // IP_RECVTOS
    ASSERT_EQ(send_msg(s, ra, 10, 0, 50, 1), 0u);
    EXPECT_EQ(mem_.read_u32(kData + 0xD0000).value(), 10u);
    settle();
    const RecvOut o = recv_msg(r, 256, 128);
    ASSERT_EQ(o.rc, 0u);
    EXPECT_EQ(o.got, 10u);
    EXPECT_EQ(o.flags, 0u);
    EXPECT_EQ(o.control_len, cmsg_space_int());
    const Cmsg c = read_cmsg(o.control);
    EXPECT_EQ(c.len, cmsg_hdr() + 4u);
    EXPECT_EQ(c.level, 0);
    EXPECT_EQ(c.type, 3);  // IP_TOS
    EXPECT_EQ(c.value, 1u);

    // v4_recv_tos_recvecn: with IP_RECVECN as well, IP_ECN (50) comes first,
    // then IP_TOS; both carry the codepoint.
    ASSERT_EQ(setopt(r, 0, 50, 1), 0u);  // IP_RECVECN
    ASSERT_EQ(send_msg(s, ra, 10, 0, 50, 1), 0u);
    settle();
    const RecvOut o2 = recv_msg(r, 256, 128);
    ASSERT_EQ(o2.rc, 0u);
    EXPECT_EQ(o2.control_len, 2 * cmsg_space_int());
    const Cmsg first = read_cmsg(o2.control);
    const Cmsg second = read_cmsg(o2.control + cmsg_space_int());
    EXPECT_EQ(first.type, 50);
    EXPECT_EQ(first.value, 1u);
    EXPECT_EQ(second.type, 3);
    EXPECT_EQ(second.value, 1u);

    // ctl2_cap_30: two messages into 30 control bytes: WSAEMSGSIZE, MSG_CTRUNC,
    // Control.len = the full size. x64 gets a 30-byte prefix; x86 gets the
    // first message and the second one's 12-byte header only.
    ASSERT_EQ(send_msg(s, ra, 10, 0, 50, 2), 0u);
    settle();
    const RecvOut t = recv_msg(r, 256, 30);
    EXPECT_EQ(t.rc, kSocketError);
    EXPECT_EQ(t.err, 10040u);
    EXPECT_EQ(t.got, 10u);
    EXPECT_EQ(t.flags, 0x200u);
    EXPECT_EQ(t.control_len, 2 * cmsg_space_int());
    std::vector<Byte> bytes(48);
    ASSERT_TRUE(mem_.read_bytes(t.control, bytes.data(), bytes.size()).is_ok());
    if (is64()) {
        // 1400000000000000 00000000 32000000 0200000000000000 140000000000 abab..
        EXPECT_EQ(bytes[24], 0x14);
        EXPECT_EQ(bytes[29], 0x00);
        EXPECT_EQ(bytes[30], 0xAB);
    } else {
        // 10000000 00000000 32000000 02000000 | 10000000 00000000 03000000 | abab
        EXPECT_EQ(bytes[16], 0x10);
        EXPECT_EQ(bytes[24], 0x03);
        EXPECT_EQ(bytes[28], 0xAB);
    }
}

// ws2_msg_probe v4_send_ecn_bad / snd4_IP_ECN_3 / v4_send_ipv6ecn_on_v4 /
// v4_send_unknown_cmsg / v4_send_flag_bogus / send_tcp / v4_send_null_msg /
// v4_send_noname_unconnected / v4_send_shortname / v4_send_null_count.
TEST_P(Ws2MsgContractTest, SendMsgRejectsWhatWindowsRejects) {
    const GuestAddr ra = kData + 0x10, sa = kData + 0x40;
    const u64 r = udp_bound(ra);
    const u64 s = udp_bound(sa);
    set_nonblocking(r);
    EXPECT_EQ(send_msg(s, ra, 10, 0, 50, 7), kSocketError);
    EXPECT_EQ(wsa_error(), 10022u);
    EXPECT_EQ(send_msg(s, ra, 10, 0, 50, 3), kSocketError);  // CE is refused
    EXPECT_EQ(wsa_error(), 10022u);
    EXPECT_EQ(send_msg(s, ra, 10, 41, 50, 1), kSocketError);  // IPV6_ECN to IPv4
    EXPECT_EQ(wsa_error(), 10022u);
    EXPECT_EQ(send_msg(s, ra, 10, 0, 999, 1), kSocketError);
    EXPECT_EQ(wsa_error(), 10022u);
    EXPECT_EQ(send_msg(s, ra, 10, 0, -1, 0, 0x10000), kSocketError);
    EXPECT_EQ(wsa_error(), 10045u);
    EXPECT_EQ(send_msg(s, 0, 10, 0, -1, 0), kSocketError);
    EXPECT_EQ(wsa_error(), 10022u);
    EXPECT_EQ(call("WSASendMsg", {s, 0, 0, kData + 0xD0000, 0, 0}), kSocketError);
    EXPECT_EQ(wsa_error(), 10014u);
    // Accepted flags (v4_send_flag_oob / _dontroute / _partial).
    EXPECT_EQ(send_msg(s, ra, 10, 0, -1, 0, 0x1), 0u);
    EXPECT_EQ(send_msg(s, ra, 10, 0, -1, 0, 0x8000), 0u);
    // NULL count without OVERLAPPED: WSAEFAULT, but the datagram was sent.
    EXPECT_EQ(send_msg(s, ra, 4, 0, -1, 0, 0, 0), kSocketError);
    EXPECT_EQ(wsa_error(), 10014u);
    settle();
    int arrived = 0;
    for (;;) {
        const RecvOut o = recv_msg(r, 256, 0);
        if (o.rc != 0) break;
        ++arrived;
    }
    EXPECT_EQ(arrived, 3);
    // send_tcp / recv_tcp: stream sockets are refused with WSAEINVAL.
    const u64 t = call("socket", {2, 1, 6});
    EXPECT_EQ(send_msg(t, 0, 10, 0, -1, 0), kSocketError);
    EXPECT_EQ(wsa_error(), 10022u);
    EXPECT_EQ(recv_msg(t, 64, 0).err, 10022u);
    // send_bad_socket.
    EXPECT_EQ(send_msg(0x1234, ra, 10, 0, -1, 0), kSocketError);
    EXPECT_EQ(wsa_error(), 10038u);
}

// ws2_msg_probe uso_recv: UDP_SEND_MSG_SIZE (IPPROTO_UDP/2) 4 splits a
// 10-byte send into datagrams of 4, 4 and 2; 0 sends one datagram.
TEST_P(Ws2MsgContractTest, SendMsgSegmentsByUdpSendMsgSize) {
    const GuestAddr ra = kData + 0x10, sa = kData + 0x40;
    const u64 r = udp_bound(ra);
    const u64 s = udp_bound(sa);
    set_nonblocking(r);
    ASSERT_EQ(send_msg(s, ra, 10, 17, 2, 4), 0u);
    EXPECT_EQ(mem_.read_u32(kData + 0xD0000).value(), 10u);
    ASSERT_EQ(send_msg(s, ra, 10, 17, 2, 0), 0u);
    settle();
    std::vector<u32> sizes;
    for (;;) {
        const RecvOut o = recv_msg(r, 256, 0);
        if (o.rc != 0) break;
        sizes.push_back(o.got);
    }
    EXPECT_EQ(sizes, (std::vector<u32>{4, 4, 2, 10}));
}

// ws2_msg_probe v4_recv_trunc: a 10-byte datagram into 4 bytes fails
// WSAEMSGSIZE with 4 bytes delivered and MSG_TRUNC (0x100).
TEST_P(Ws2MsgContractTest, RecvMsgTruncationFailsWithMsgSize) {
    const GuestAddr ra = kData + 0x10, sa = kData + 0x40;
    const u64 r = udp_bound(ra);
    const u64 s = udp_bound(sa);
    set_nonblocking(r);
    ASSERT_EQ(send_msg(s, ra, 10, 0, -1, 0), 0u);
    settle();
    const RecvOut o = recv_msg(r, 4, 0);
    EXPECT_EQ(o.rc, kSocketError);
    EXPECT_EQ(o.err, 10040u);
    EXPECT_EQ(o.got, 4u);
    EXPECT_EQ(o.flags, 0x100u);
    // v4_recv_empty: nothing queued -> WSAEWOULDBLOCK, count untouched.
    const RecvOut e = recv_msg(r, 64, 64);
    EXPECT_EQ(e.err, 10035u);
    EXPECT_EQ(e.got, 0xFFFFu);
}

// ws2_msg_probe x_*: receive-control options on a stream socket are
// WSAEINVAL, a 1-byte value is WSAEFAULT, the stored value reads back as a
// normalised BOOL, an IPv4 socket accepts IPv6-level ones, and a V6ONLY IPv6
// socket refuses the IP-level ones.
TEST_P(Ws2MsgContractTest, ReceiveControlOptionRules) {
    const u64 u4 = call("socket", {2, 2, 17});
    EXPECT_EQ(setopt(u4, 41, 19, 1), 0u);  // IPV6_PKTINFO on AF_INET
    EXPECT_EQ(setopt(u4, 0, 40, 5), 0u);   // IP_RECVTOS
    (void)mem_.write_u32(kData + 0xE0030, 4);
    ASSERT_EQ(call("getsockopt", {u4, 0, 40, kData + 0xE0040, kData + 0xE0030}), 0u);
    EXPECT_EQ(mem_.read_u32(kData + 0xE0040).value(), 1u);
    ASSERT_EQ(call("getsockopt", {u4, 0, 50, kData + 0xE0040, kData + 0xE0030}), 0u);
    EXPECT_EQ(mem_.read_u32(kData + 0xE0040).value(), 0u);  // IP_RECVECN
    EXPECT_EQ(setopt(u4, 0, 19, 1, 1), kSocketError);
    EXPECT_EQ(wsa_error(), 10014u);
    const u64 t = call("socket", {2, 1, 6});
    EXPECT_EQ(setopt(t, 0, 19, 1), kSocketError);
    EXPECT_EQ(wsa_error(), 10022u);
    const u64 v6 = call("socket", {23, 2, 17});
    EXPECT_EQ(setopt(v6, 0, 19, 1), kSocketError);
    EXPECT_EQ(wsa_error(), 10022u);
    EXPECT_EQ(setopt(v6, 41, 50, 1), 0u);  // IPV6_RECVECN
}

// ws2_ovres_probe map: WSAGetOverlappedResult maps OVERLAPPED.Internal to a
// Winsock error, always reports InternalHigh in *lpcbTransfer, writes
// *lpdwFlags only on success, and fails WSA_IO_INCOMPLETE (996) for a
// pending operation without touching the outputs (gor_pending_nowait). A bad
// socket is WSAENOTSOCK even for a completed OVERLAPPED (gor_bad_socket).
TEST_P(Ws2MsgContractTest, GetOverlappedResultMapsStatusesLikeWindows) {
    const u64 s = call("socket", {2, 2, 17});
    const GuestAddr ov = kData + 0x1000;
    const GuestAddr xfer = kData + 0x1100, flags = kData + 0x1104;
    const u32 high = is64() ? 8u : 4u;
    struct Row { u32 status; u32 ok; u32 err; };
    const Row rows[] = {
        {0x00000000, 1, 0},     {0x80000005, 0, 10040}, {0xC0000001, 0, 10022},
        {0xC0000120, 0, 995},   {0xC000020D, 0, 10054}, {0xC0000236, 0, 10061},
        {0xC0000241, 0, 10053}, {0xC00000B5, 0, 10060}, {0xC000013B, 0, 10053},
        {0xC000023C, 0, 10051}, {0xC000023D, 0, 10065}, {0xC0000237, 0, 10101},
        {0xC000A012, 0, 10052}, {0xC00000B0, 0, 10058}, {0x00000102, 1, 1460},
    };
    for (const Row& row : rows) {
        put_ptr(ov, row.status);
        put_ptr(ov + high, 7);
        (void)mem_.write_u32(xfer, 0xAAAA);
        (void)mem_.write_u32(flags, 0xBBBB);
        const u64 rc = call("WSAGetOverlappedResult", {s, ov, xfer, 0, flags});
        EXPECT_EQ(rc, row.ok) << std::hex << row.status;
        EXPECT_EQ(wsa_error(), row.err) << std::hex << row.status;
        EXPECT_EQ(mem_.read_u32(xfer).value(), 7u);
        EXPECT_EQ(mem_.read_u32(flags).value(), row.ok ? 0u : 0xBBBBu);
    }
    put_ptr(ov, 0x103);  // STATUS_PENDING
    (void)mem_.write_u32(xfer, 0xAAAA);
    EXPECT_EQ(call("WSAGetOverlappedResult", {s, ov, xfer, 0, flags}), 0u);
    EXPECT_EQ(wsa_error(), 996u);
    EXPECT_EQ(mem_.read_u32(xfer).value(), 0xAAAAu);
    put_ptr(ov, 0);
    EXPECT_EQ(call("WSAGetOverlappedResult", {0x1234, ov, xfer, 0, flags}), 0u);
    EXPECT_EQ(wsa_error(), 10038u);
}

// ws2_ovres_probe sendto_ov / sendto_routine / sendto_nullcount_sync /
// sendto_noname / sendto_flag_oob: an overlapped WSASendTo that completes
// inline returns 0 with Internal/InternalHigh final and hEvent signalled; with
// a completion routine it reports WSA_IO_PENDING and queues the routine.
TEST_P(Ws2MsgContractTest, SendToOverlappedCompletesInline) {
    const GuestAddr ra = kData + 0x10, sa = kData + 0x40;
    const u64 r = udp_bound(ra);
    const u64 s = udp_bound(sa);
    set_nonblocking(r);
    const GuestAddr data = kData + 0x2000, wsabuf = kData + 0x2100;
    build_wsabuf(wsabuf, data, 10);
    const u64 ev = call("WSACreateEvent", {});
    const GuestAddr ov = kData + 0x3000;
    const u32 high = is64() ? 8u : 4u;
    const u32 event_off = is64() ? 24u : 16u;
    put_ptr(ov, 0x1111);
    put_ptr(ov + high, 0x2222);
    put_ptr(event_off + ov, ev);
    const GuestAddr sent = kData + 0x3100;
    (void)mem_.write_u32(sent, 0xCCCC);
    EXPECT_EQ(call("WSASendTo", {s, wsabuf, 1, sent, 0, ra, 16, ov, 0}), 0u);
    EXPECT_EQ(mem_.read_u32(sent).value(), 10u);
    EXPECT_EQ(get_ptr(ov), 0u);
    EXPECT_EQ(get_ptr(ov + high), 10u);
    put_ptr(kData + 0x3200, ev);
    EXPECT_EQ(call("WSAWaitForMultipleEvents", {1, kData + 0x3200, 1, 0, 0}), 0u);

    struct Apc { u32 err; u32 bytes; GuestAddr ov; };
    std::vector<Apc> apcs;
    mgr_.set_wsa_completion_routine_queue(
        [&](u32, GuestAddr, u32 err, u32 bytes, GuestAddr o, u32) {
            apcs.push_back({err, bytes, o});
        });
    EXPECT_EQ(call("WSASendTo", {s, wsabuf, 1, sent, 0, ra, 16, ov, 0x401000}), kSocketError);
    EXPECT_EQ(wsa_error(), 997u);
    ASSERT_EQ(apcs.size(), 1u);
    EXPECT_EQ(apcs[0].err, 0u);
    EXPECT_EQ(apcs[0].bytes, 10u);

    EXPECT_EQ(call("WSASendTo", {s, wsabuf, 1, 0, 0, ra, 16, 0, 0}), kSocketError);
    EXPECT_EQ(wsa_error(), 10014u);
    EXPECT_EQ(call("WSASendTo", {s, wsabuf, 1, sent, 0, 0, 0, 0, 0}), kSocketError);
    EXPECT_EQ(wsa_error(), 10057u);
    EXPECT_EQ(call("WSASendTo", {s, wsabuf, 1, sent, 1, ra, 16, 0, 0}), kSocketError);
    EXPECT_EQ(wsa_error(), 10045u);
    EXPECT_EQ(call("WSASendTo", {s, wsabuf, 1, sent, 0, ra, 8, 0, 0}), kSocketError);
    EXPECT_EQ(wsa_error(), 10014u);
    settle();
    int arrived = 0;
    for (;;) {
        const RecvOut o = recv_msg(r, 256, 0);
        if (o.rc != 0) break;
        ++arrived;
    }
    EXPECT_EQ(arrived, 3);  // event send, routine send, NULL-count send
}

// ws2_ovres_probe recvfrom_short_fromlen / _left and recvfrom_trunc_sync.
TEST_P(Ws2MsgContractTest, RecvFromChecksFromlenFirstAndReportsTruncation) {
    const GuestAddr ra = kData + 0x10, sa = kData + 0x40;
    const u64 r = udp_bound(ra);
    const u64 s = udp_bound(sa);
    set_nonblocking(r);
    ASSERT_EQ(send_msg(s, ra, 10, 0, -1, 0), 0u);
    settle();
    const GuestAddr buf = kData + 0x2000, wsabuf = kData + 0x2100;
    const GuestAddr got = kData + 0x2200, fl = kData + 0x2204;
    const GuestAddr from = kData + 0x2300, fromlen = kData + 0x2380;
    build_wsabuf(wsabuf, buf, 64);
    (void)mem_.write_u32(fl, 0);
    (void)mem_.write_u32(fromlen, 8);
    EXPECT_EQ(call("WSARecvFrom", {r, wsabuf, 1, got, fl, from, fromlen, 0, 0}), kSocketError);
    EXPECT_EQ(wsa_error(), 10014u);
    EXPECT_EQ(mem_.read_u32(fromlen).value(), 8u);
    // The datagram is still there; a 4-byte buffer takes its head and fails.
    build_wsabuf(wsabuf, buf, 4);
    (void)mem_.write_u32(fromlen, 16);
    EXPECT_EQ(call("WSARecvFrom", {r, wsabuf, 1, got, fl, from, fromlen, 0, 0}), kSocketError);
    EXPECT_EQ(wsa_error(), 10040u);
    EXPECT_EQ(mem_.read_u32(got).value(), 4u);
}

// ws2_ovres_probe gor_cancelled: CancelIoEx completes a pending receive with
// STATUS_CANCELLED; WSAGetOverlappedResult reports WSA_OPERATION_ABORTED with
// the count written (0) and the flags untouched.
TEST_P(Ws2MsgContractTest, CancelCompletesPendingReceiveWithOperationAborted) {
    const GuestAddr ra = kData + 0x10;
    const u64 r = udp_bound(ra);
    const GuestAddr buf = kData + 0x2000, wsabuf = kData + 0x2100;
    const GuestAddr got = kData + 0x2200, fl = kData + 0x2204;
    build_wsabuf(wsabuf, buf, 64);
    (void)mem_.write_u32(fl, 0);
    const GuestAddr ov = kData + 0x3000;
    put_ptr(ov, 0);
    put_ptr(ov + (is64() ? 8u : 4u), 0);
    EXPECT_EQ(call("WSARecv", {r, wsabuf, 1, got, fl, ov, 0}), kSocketError);
    EXPECT_EQ(wsa_error(), 997u);
    EXPECT_EQ(mgr_.cancel_overlapped_socket_io(static_cast<u32>(r), ov, false, 0), 1u);
    EXPECT_EQ(get_ptr(ov) & 0xFFFFFFFFu, 0xC0000120u);
    const GuestAddr xfer = kData + 0x3100, flags = kData + 0x3104;
    (void)mem_.write_u32(xfer, 0xAAAA);
    (void)mem_.write_u32(flags, 0xBBBB);
    EXPECT_EQ(call("WSAGetOverlappedResult", {r, ov, xfer, 0, flags}), 0u);
    EXPECT_EQ(wsa_error(), 995u);
    EXPECT_EQ(mem_.read_u32(xfer).value(), 0u);
    EXPECT_EQ(mem_.read_u32(flags).value(), 0xBBBBu);
}

// ws2_ovres_probe recv_immediate: an overlapped receive whose data is already
// queued returns 0 with Internal = 0, InternalHigh = count and hEvent set.
TEST_P(Ws2MsgContractTest, OverlappedReceiveCompletesInlineWhenDataIsQueued) {
    const GuestAddr ra = kData + 0x10, sa = kData + 0x40;
    const u64 r = udp_bound(ra);
    const u64 s = udp_bound(sa);
    ASSERT_EQ(send_msg(s, ra, 3, 0, -1, 0), 0u);
    settle();
    const GuestAddr buf = kData + 0x2000, wsabuf = kData + 0x2100;
    const GuestAddr got = kData + 0x2200, fl = kData + 0x2204;
    build_wsabuf(wsabuf, buf, 64);
    (void)mem_.write_u32(fl, 0);
    const u64 ev = call("WSACreateEvent", {});
    const GuestAddr ov = kData + 0x3000;
    put_ptr(ov, 0x1111);
    put_ptr(ov + (is64() ? 8u : 4u), 0x2222);
    put_ptr(ov + (is64() ? 24u : 16u), ev);
    EXPECT_EQ(call("WSARecv", {r, wsabuf, 1, got, fl, ov, 0}), 0u);
    EXPECT_EQ(mem_.read_u32(got).value(), 3u);
    EXPECT_EQ(get_ptr(ov), 0u);
    EXPECT_EQ(get_ptr(ov + (is64() ? 8u : 4u)), 3u);
    put_ptr(kData + 0x3200, ev);
    EXPECT_EQ(call("WSAWaitForMultipleEvents", {1, kData + 0x3200, 1, 0, 0}), 0u);

    // A synchronous datagram WSARecv that fits is a plain success
    // (ws2_ovres_probe rt_recvfrom_immediate delivers 10 of 10, rc=0).
    ASSERT_EQ(send_msg(s, ra, 10, 0, -1, 0), 0u);
    settle();
    EXPECT_EQ(call("WSARecv", {r, wsabuf, 1, got, fl, 0, 0}), 0u);
    EXPECT_EQ(mem_.read_u32(got).value(), 10u);
}

// ws2_misc_probe inet_addr lines: Windows' grammar (1-4 parts, octal and hex,
// trailing whitespace ends the address, leading whitespace does not), last
// error untouched except for NULL (WSAEFAULT).
TEST_P(Ws2MsgContractTest, InetAddrFollowsWindowsGrammar) {
    struct Row { const char* in; u32 v; };
    const Row rows[] = {
        {"1.2.3.4", 0x04030201}, {"1.2.3", 0x03000201}, {"1.2", 0x02000001},
        {"1", 0x01000000}, {"0x7f.1", 0x0100007f}, {"0177.0.0.1", 0x0100007f},
        {"0x7f000001", 0x0100007f}, {"017700000001", 0x0100007f},
        {"1.2.3.256", 0xffffffff}, {"1.2.65535", 0xffff0201}, {"1.16777215", 0xffffff01},
        {"4294967296", 0xffffffff}, {"", 0xffffffff}, {" ", 0x0},
        {"  1.2.3.4", 0xffffffff}, {"1.2.3.4 ", 0x04030201}, {"1.2.3.4x", 0xffffffff},
        {"1.2.3.4 x", 0x04030201}, {"1..2.3", 0xffffffff}, {"1.2.3.4.5", 0xffffffff},
        {"0x", 0xffffffff}, {"08", 0xffffffff}, {"1.2.3.4\t", 0x04030201},
        {"-1", 0xffffffff}, {"1.2.3.", 0xffffffff}, {".1.2.3", 0xffffffff},
    };
    const GuestAddr str = kData + 0x4000;
    for (const Row& row : rows) {
        (void)mem_.write_bytes(str, reinterpret_cast<const Byte*>(row.in), std::strlen(row.in) + 1);
        call("WSASetLastError", {0xDEAD});
        EXPECT_EQ(static_cast<u32>(call("inet_addr", {str})), row.v) << '"' << row.in << '"';
        EXPECT_EQ(wsa_error(), 0xDEADu) << row.in;
    }
    EXPECT_EQ(static_cast<u32>(call("inet_addr", {0})), 0xffffffffu);
    EXPECT_EQ(wsa_error(), 10014u);
}

// ws2_misc_probe inet_ntoa / inet_ntoa_same_buffer / ntop_*.
TEST_P(Ws2MsgContractTest, InetNtoaAndNtopMatchWindows) {
    call("WSASetLastError", {0xDEAD});
    const u64 p = call("inet_ntoa", {0x04030201});
    ASSERT_NE(p, 0u);
    EXPECT_EQ(wsa_error(), 0u);
    char text[32] = {};
    ASSERT_TRUE(mem_.read_bytes(p, reinterpret_cast<Byte*>(text), 16).is_ok());
    EXPECT_STREQ(text, "1.2.3.4");
    EXPECT_EQ(call("inet_ntoa", {0xFFFFFFFF}), p);  // same per-thread buffer
    const GuestAddr src = kData + 0x4100, dst = kData + 0x4200;
    (void)mem_.write_u32(src, 0x04030201);
    EXPECT_EQ(call("inet_ntop", {2, src, dst, 4}), 0u);
    EXPECT_EQ(wsa_error(), 10022u);
    EXPECT_EQ(call("inet_ntop", {2, src, 0, 16}), 0u);
    EXPECT_EQ(wsa_error(), 10022u);
    EXPECT_EQ(call("inet_ntop", {30, src, dst, 64}), 0u);  // Darwin's AF_INET6
    EXPECT_EQ(wsa_error(), 10047u);
    EXPECT_EQ(call("inet_ntop", {2, src, dst, 8}), dst);
    EXPECT_EQ(call("inet_ntop", {2, src, dst, 7}), 0u);
    EXPECT_EQ(wsa_error(), 10022u);
}

// ws2_misc_probe close_bogus / close_null / set_bogus / reset_bogus /
// close_twice / enum_bad_socket / enum_null_out / enum_bad_event / enum_ok.
TEST_P(Ws2MsgContractTest, EventHandleAndEnumNetworkEventsErrors) {
    EXPECT_EQ(call("WSACloseEvent", {0x1234}), 0u);
    EXPECT_EQ(wsa_error(), 6u);
    EXPECT_EQ(call("WSACloseEvent", {0}), 0u);
    EXPECT_EQ(wsa_error(), 6u);
    EXPECT_EQ(call("WSASetEvent", {0x1234}), 0u);
    EXPECT_EQ(wsa_error(), 6u);
    EXPECT_EQ(call("WSAResetEvent", {0x1234}), 0u);
    EXPECT_EQ(wsa_error(), 6u);
    const u64 ev = call("WSACreateEvent", {});
    EXPECT_EQ(call("WSACloseEvent", {ev}), 1u);
    EXPECT_EQ(call("WSACloseEvent", {ev}), 0u);
    EXPECT_EQ(wsa_error(), 6u);

    const GuestAddr ne = kData + 0x5000;
    EXPECT_EQ(call("WSAEnumNetworkEvents", {0x1234, 0, ne}), kSocketError);
    EXPECT_EQ(wsa_error(), 10038u);
    const u64 s = call("socket", {2, 2, 17});
    const u64 e2 = call("WSACreateEvent", {});
    ASSERT_EQ(call("WSAEventSelect", {s, e2, 1}), 0u);
    ASSERT_EQ(call("WSASetEvent", {e2}), 1u);
    EXPECT_EQ(call("WSAEnumNetworkEvents", {s, e2, 0}), kSocketError);
    EXPECT_EQ(wsa_error(), 10022u);
    put_ptr(kData + 0x5100, e2);
    EXPECT_EQ(call("WSAWaitForMultipleEvents", {1, kData + 0x5100, 1, 0, 0}), 0u);  // still set
    std::vector<Byte> fill(44, 0xCC);
    (void)mem_.write_bytes(ne, fill.data(), fill.size());
    EXPECT_EQ(call("WSAEnumNetworkEvents", {s, e2, ne}), 0u);
    EXPECT_EQ(mem_.read_u32(ne).value(), 0u);
    EXPECT_EQ(mem_.read_u32(ne + 4).value(), 0xCCCCCCCCu);  // iErrorCode[0] untouched
    EXPECT_EQ(call("WSAWaitForMultipleEvents", {1, kData + 0x5100, 1, 0, 0}), 258u);
    EXPECT_EQ(call("WSAEnumNetworkEvents", {s, 0x1234, ne}), kSocketError);
    EXPECT_EQ(wsa_error(), 10038u);
    // wsasocket_registered_io: WSA_FLAG_REGISTERED_IO is accepted.
    const u64 rio = call("WSASocketW", {2, 2, 17, 0, 0, 0x01 | 0x100});
    EXPECT_NE(static_cast<u32>(rio), 0xFFFFFFFFu);
}

// ws2_misc_probe ghbn_empty / ghbn_localhost: "" is the local host, and
// "localhost" is reported under the computer's own name.
TEST_P(Ws2MsgContractTest, GetHostByNameEmptyAndLocalhost) {
    const GuestAddr name = kData + 0x6000;
    (void)mem_.write_u8(name, 0);
    const u64 h = call("gethostbyname", {name});
    ASSERT_NE(h, 0u);
    // HOSTENT: h_name, h_aliases, h_addrtype (short) at 2P, h_length at 2P+2.
    EXPECT_EQ(mem_.read_u16(h + 2 * ptr_size()).value(), 2u);
    EXPECT_EQ(mem_.read_u16(h + 2 * ptr_size() + 2).value(), 4u);
    const char* lh = "localhost";
    (void)mem_.write_bytes(name, reinterpret_cast<const Byte*>(lh), std::strlen(lh) + 1);
    const u64 h2 = call("gethostbyname", {name});
    ASSERT_NE(h2, 0u);
    char got[64] = {};
    (void)mem_.read_bytes(get_ptr(h2), reinterpret_cast<Byte*>(got), 63);
    (void)mem_.write_u32(kData + 0x6100, 0);
    ASSERT_EQ(call("gethostname", {kData + 0x6200, 256}), 0u);
    char host[64] = {};
    (void)mem_.read_bytes(kData + 0x6200, reinterpret_cast<Byte*>(host), 63);
    EXPECT_STREQ(got, host);
}

// ws2_misc_probe acceptex_data_*: with dwReceiveDataLength > 0, AcceptEx
// completes only once the first data arrives, delivering it at the front of
// lpOutputBuffer; GetAcceptExSockaddrs then reports a 16-byte IPv4 address.
TEST_P(Ws2MsgContractTest, AcceptExWithReceiveDataWaitsForData) {
    const u64 l = call("socket", {2, 1, 6});
    const GuestAddr sa = kData + 0x10;
    (void)mem_.write_u16(sa, 2);
    (void)mem_.write_u16(sa + 2, 0);
    (void)mem_.write_u32(sa + 4, htonl(INADDR_LOOPBACK));
    ASSERT_EQ(call("bind", {l, sa, 16}), 0u);
    (void)mem_.write_u32(kData + 0xE0000, 16);
    ASSERT_EQ(call("getsockname", {l, sa, kData + 0xE0000}), 0u);
    ASSERT_EQ(call("listen", {l, 4}), 0u);
    const u64 acc = call("socket", {2, 1, 6});
    const u64 ev = call("WSACreateEvent", {});
    const GuestAddr ov = kData + 0x3000, out = kData + 0x3400, got = kData + 0x3800;
    for (u32 i = 0; i < 4 * ptr_size(); i += 4) (void)mem_.write_u32(ov + i, 0);
    put_ptr(ov + (is64() ? 24u : 16u), ev);
    EXPECT_EQ(call("AcceptEx", {l, acc, out, 16, 32, 32, got, ov}), 0u);
    EXPECT_EQ(wsa_error(), 997u);
    const int client = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in host{};
    host.sin_family = AF_INET;
    host.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    host.sin_port = static_cast<in_port_t>(mem_.read_u16(sa + 2).value());
    ASSERT_EQ(::connect(client, reinterpret_cast<sockaddr*>(&host), sizeof(host)), 0);
    put_ptr(kData + 0x3900, ev);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(call("WSAWaitForMultipleEvents", {1, kData + 0x3900, 1, 0, 0}), 258u);
    ASSERT_EQ(::send(client, "hello", 5, 0), 5);
    EXPECT_EQ(call("WSAWaitForMultipleEvents", {1, kData + 0x3900, 1, 2000, 0}), 0u);
    const GuestAddr xfer = kData + 0x3A00, flags = kData + 0x3A04;
    EXPECT_EQ(call("WSAGetOverlappedResult", {l, ov, xfer, 0, flags}), 1u);
    EXPECT_EQ(mem_.read_u32(xfer).value(), 5u);
    char data[6] = {};
    ASSERT_TRUE(mem_.read_bytes(out, reinterpret_cast<Byte*>(data), 5).is_ok());
    EXPECT_STREQ(data, "hello");
    const GuestAddr la = kData + 0x3B00, ll = kData + 0x3B10, ra = kData + 0x3B20,
                    rl = kData + 0x3B30;
    call("GetAcceptExSockaddrs", {out, 16, 32, 32, la, ll, ra, rl});
    EXPECT_EQ(mem_.read_u32(ll).value(), 16u);
    EXPECT_EQ(mem_.read_u32(rl).value(), 16u);
    ::close(client);
}

// Learn WSARecv: overlapped receives on a stream are filled in the order they
// were issued. Many of them pend on one socket without a host thread each.
TEST_P(Ws2MsgContractTest, PendingStreamReceivesCompleteInIssueOrder) {
    int peer = -1;
    const u64 s = tcp_connected(&peer);
    ASSERT_GE(peer, 0);
    constexpr u32 kCount = 256;
    const GuestAddr base = kData + 0x40000;
    auto ov_at = [&](u32 i) { return base + i * 0x40; };
    std::mutex lock;
    std::condition_variable cv;
    std::vector<GuestAddr> order;
    mgr_.set_overlapped_completion_callback(
        [&](Handle, u32, GuestAddr ov, bool, u32, u32, bool) {
            std::lock_guard<std::mutex> g(lock);
            order.push_back(ov);
            cv.notify_all();
        });
    struct StopCompletions {
        Ws2Manager& mgr;
        ~StopCompletions() {
            mgr.shutdown_overlapped_socket_io();
            mgr.clear_overlapped_completion_callback();
        }
    } stop_completions{mgr_};

    const unsigned threads_before = host_thread_count();
    for (u32 i = 0; i < kCount; ++i) post_recv(s, ov_at(i), 4, 0);
    EXPECT_LE(host_thread_count(), threads_before + 1);

    std::vector<u8> stream(kCount * 4);
    for (u32 i = 0; i < kCount; ++i) std::memcpy(&stream[i * 4], &i, 4);
    ASSERT_EQ(::send(peer, stream.data(), stream.size(), 0),
              static_cast<ssize_t>(stream.size()));
    {
        std::unique_lock<std::mutex> g(lock);
        ASSERT_TRUE(cv.wait_for(g, std::chrono::seconds(5),
                                [&] { return order.size() == kCount; }));
    }
    std::vector<u8> received;
    for (u32 i = 0; i < kCount; ++i) {
        EXPECT_EQ(order[i], ov_at(i)) << i;
        EXPECT_EQ(get_ptr(ov_at(i)) & 0xFFFFFFFFu, 0u) << i;
        const u64 n = get_ptr(ov_at(i) + ptr_size());
        EXPECT_GE(n, 1u) << i;
        EXPECT_LE(n, 4u) << i;
        for (u32 b = 0; b < n && b < 4; ++b) {
            received.push_back(mem_.read_u8(ov_at(i) + 0x38 + b).value());
        }
    }
    EXPECT_TRUE(std::equal(received.begin(), received.end(), stream.begin()));
    ::close(peer);
}

// ws2_ovres_probe cancel / gor_cancelled: CancelIoEx completes a pending
// receive at once with STATUS_CANCELLED, and the cancelled receive takes none
// of the bytes that arrive afterwards.
TEST_P(Ws2MsgContractTest, CancelledPendingReceiveCompletesAtOnceAndLeavesData) {
    int peer = -1;
    const u64 s = tcp_connected(&peer);
    ASSERT_GE(peer, 0);
    const u64 ev = call("WSACreateEvent", {});
    const GuestAddr ov = kData + 0x3000;
    post_recv(s, ov, 16, ev);
    settle();
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(mgr_.cancel_overlapped_socket_io(static_cast<u32>(s), ov, false, 0), 1u);
    EXPECT_EQ(wait_event(ev, 1000), 0u);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(5));
    EXPECT_EQ(get_ptr(ov) & 0xFFFFFFFFu, 0xC0000120u);
    ASSERT_EQ(::send(peer, "abc", 3, 0), 3);
    settle();
    EXPECT_EQ(call("recv", {s, kData + 0x4000, 16, 0}), 3u);
    ::close(peer);
}

// ws2_ovres_probe shutdown_rd_under_recv (wait=258 internal=0x103): a receive
// pending when shutdown(SD_RECEIVE) is called stays pending, and closesocket
// then completes it like any pending stream receive (closed_under_recv:
// internal=0xc0000241).
TEST_P(Ws2MsgContractTest, ShutdownReceiveParksPendingReceiveUntilClose) {
    int peer = -1;
    const u64 s = tcp_connected(&peer);
    ASSERT_GE(peer, 0);
    const u64 ev = call("WSACreateEvent", {});
    const GuestAddr ov = kData + 0x3000;
    post_recv(s, ov, 16, ev);
    settle();
    ASSERT_EQ(call("shutdown", {s, 0}), 0u);
    const double cpu_before = process_cpu_seconds();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_LT(process_cpu_seconds() - cpu_before, 0.05) << "a parked receive must not spin";
    EXPECT_EQ(wait_event(ev, 0), 258u);
    EXPECT_EQ(get_ptr(ov) & 0xFFFFFFFFu, 0x103u);
    EXPECT_EQ(call("closesocket", {s}), 0u);
    EXPECT_EQ(wait_event(ev, 1000), 0u);
    EXPECT_EQ(get_ptr(ov) & 0xFFFFFFFFu, 0xC0000241u);
    ::close(peer);
}

// ws2_ovres_probe close_udp_recv (wait=0 internal=0xc0000120): closesocket
// completes a datagram receive that is pending with STATUS_CANCELLED.
TEST_P(Ws2MsgContractTest, CloseCompletesPendingDatagramReceive) {
    const u64 r = udp_bound(kData + 0x10);
    const u64 ev = call("WSACreateEvent", {});
    const GuestAddr ov = kData + 0x3000;
    post_recv(r, ov, 64, ev);
    settle();
    EXPECT_EQ(call("closesocket", {r}), 0u);
    EXPECT_EQ(wait_event(ev, 1000), 0u);
    EXPECT_EQ(get_ptr(ov) & 0xFFFFFFFFu, 0xC0000120u);
    EXPECT_EQ(get_ptr(ov + ptr_size()), 0u);
}

// ws2_ovres_probe gor_wait_true and nev_gor_wait_pending (ok=1 le=0 xfer=0x5
// flags=0x0): with fWait TRUE, WSAGetOverlappedResult on a pending receive
// returns once it completes, with an event or (outside Learn's contract)
// without one.
TEST_P(Ws2MsgContractTest, GetOverlappedResultWaitReturnsOnceReceiveCompletes) {
    const GuestAddr ra = kData + 0x10;
    const u64 r = udp_bound(ra);
    const in_port_t port = static_cast<in_port_t>(mem_.read_u16(ra + 2).value());
    for (const bool with_event : {true, false}) {
        const u64 ev = with_event ? call("WSACreateEvent", {}) : 0;
        const GuestAddr ov = kData + 0x3000;
        post_recv(r, ov, 64, ev);
        std::thread sender([port] {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
            sockaddr_in to{};
            to.sin_family = AF_INET;
            to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            to.sin_port = port;
            (void)::sendto(fd, "hello", 5, 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
            ::close(fd);
        });
        const GuestAddr xfer = kData + 0x3100, flags = kData + 0x3104;
        (void)mem_.write_u32(xfer, 0xAAAA);
        (void)mem_.write_u32(flags, 0xBBBB);
        EXPECT_EQ(call("WSAGetOverlappedResult", {r, ov, xfer, 1, flags}), 1u) << with_event;
        EXPECT_EQ(wsa_error(), 0u);
        EXPECT_EQ(mem_.read_u32(xfer).value(), 5u);
        EXPECT_EQ(mem_.read_u32(flags).value(), 0u);
        sender.join();
    }
}

// ws2_ovres_probe nev_gor_wait_completed (ok=1 le=0 xfer=0x5 flags=0x0
// t=imm): fWait TRUE without an event on a receive that already completed
// returns at once.
TEST_P(Ws2MsgContractTest, GetOverlappedResultWaitWithoutEventOnCompletedReceive) {
    int peer = -1;
    const u64 s = tcp_connected(&peer);
    ASSERT_GE(peer, 0);
    const GuestAddr ov = kData + 0x3000;
    post_recv(s, ov, 64, 0);
    ASSERT_EQ(::send(peer, "abcde", 5, 0), 5);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((get_ptr(ov) & 0xFFFFFFFFu) == 0x103u &&
           std::chrono::steady_clock::now() < deadline) {
        settle();
    }
    const GuestAddr xfer = kData + 0x3100, flags = kData + 0x3104;
    (void)mem_.write_u32(xfer, 0xAAAA);
    (void)mem_.write_u32(flags, 0xBBBB);
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_EQ(call("WSAGetOverlappedResult", {s, ov, xfer, 1, flags}), 1u);
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::milliseconds(100));
    EXPECT_EQ(wsa_error(), 0u);
    EXPECT_EQ(mem_.read_u32(xfer).value(), 5u);
    EXPECT_EQ(mem_.read_u32(flags).value(), 0u);
    ::close(peer);
}

// ws2_ovres_probe zero_recv_empty (rc=-1 err=997), zero_recv_empty_wait300
// (258), zero_recv_data_arrived (0), zero_gor (xfer=0x0 internal=0x0) and
// zero_recv_left (5): with nothing queued a zero-length overlapped receive
// pends, completes with no bytes once data arrives, and leaves the data.
TEST_P(Ws2MsgContractTest, ZeroLengthReceiveCompletesOnReadabilityWithoutConsuming) {
    int peer = -1;
    const u64 s = tcp_connected(&peer);
    ASSERT_GE(peer, 0);
    const u64 ev = call("WSACreateEvent", {});
    const GuestAddr ov = kData + 0x3000;
    post_recv(s, ov, 0, ev);
    settle();
    EXPECT_EQ(wait_event(ev, 0), 258u);
    ASSERT_EQ(::send(peer, "abc", 3, 0), 3);
    EXPECT_EQ(wait_event(ev, 1000), 0u);
    EXPECT_EQ(get_ptr(ov) & 0xFFFFFFFFu, 0u);
    EXPECT_EQ(get_ptr(ov + ptr_size()), 0u);
    EXPECT_EQ(call("recv", {s, kData + 0x4000, 16, 0}), 3u);
    ::close(peer);
}

// ws2_ovres_probe zero_recv_queued (rc=0 got=0x0 internal=0x0
// internalhigh=0 sig=1), zero_recv_queued_left (5) and zero_then_recv (5):
// with data queued it completes at once and the data stays queued.
TEST_P(Ws2MsgContractTest, ZeroLengthReceiveWithDataQueuedCompletesAtOnce) {
    int peer = -1;
    const u64 s = tcp_connected(&peer);
    ASSERT_GE(peer, 0);
    ASSERT_EQ(::send(peer, "abcde", 5, 0), 5);
    settle();
    const u64 ev = call("WSACreateEvent", {});
    const GuestAddr ov = kData + 0x3000;
    for (u32 b = 0; b < 0x20; b += 4) (void)mem_.write_u32(ov + b, 0x1111);
    put_ptr(ov + (is64() ? 24u : 16u), ev);
    build_wsabuf(ov + 0x20, ov + 0x38, 0);
    (void)mem_.write_u32(kData + 0xE0200, 0);
    (void)mem_.write_u32(kData + 0xE0204, 0xCCCC);
    EXPECT_EQ(call("WSARecv", {s, ov + 0x20, 1, kData + 0xE0204, kData + 0xE0200, ov, 0}), 0u);
    EXPECT_EQ(mem_.read_u32(kData + 0xE0204).value(), 0u);
    EXPECT_EQ(get_ptr(ov) & 0xFFFFFFFFu, 0u);
    EXPECT_EQ(get_ptr(ov + ptr_size()), 0u);
    EXPECT_EQ(wait_event(ev, 0), 0u);
    EXPECT_EQ(call("recv", {s, kData + 0x4000, 16, 0}), 5u);
    ::close(peer);
}

// ws2_ovres_probe zero_recv_before_fin (err=997), zero_recv_fin_wait (0) and
// zero_gor_fin (ok=1 xfer=0x0 internal=0x0): the peer's FIN completes a
// pending zero-length receive with no bytes.
TEST_P(Ws2MsgContractTest, ZeroLengthReceiveCompletesOnPeerFin) {
    int peer = -1;
    const u64 s = tcp_connected(&peer);
    ASSERT_GE(peer, 0);
    const u64 ev = call("WSACreateEvent", {});
    const GuestAddr ov = kData + 0x3000;
    post_recv(s, ov, 0, ev);
    ASSERT_EQ(::shutdown(peer, SHUT_WR), 0);
    EXPECT_EQ(wait_event(ev, 1000), 0u);
    EXPECT_EQ(get_ptr(ov) & 0xFFFFFFFFu, 0u);
    EXPECT_EQ(get_ptr(ov + ptr_size()), 0u);
    ::close(peer);
}

// ws2_ovres_probe cancel / gor_cancelled: CancelIoEx completes a pending send
// at once with STATUS_CANCELLED. Learn WSASend: sends on a stream go out in
// issue order, so the send queued behind the cancelled one is the next to
// put its bytes on the stream.
TEST_P(Ws2MsgContractTest, CancelledPendingSendCompletesAtOnceAndNextSendProceeds) {
    int peer = -1;
    const u64 s = tcp_connected(&peer);
    ASSERT_GE(peer, 0);
    set_nonblocking(s);
    const size_t filled = fill_send_buffer(s, peer);
    const u64 ev1 = call("WSACreateEvent", {}), ev2 = call("WSACreateEvent", {});
    const GuestAddr ov1 = kData + 0x3000, ov2 = kData + 0x3100;
    ASSERT_EQ(post_send(s, ov1, kData + 0x20000, 1000, 0x11, ev1), kSocketError);
    EXPECT_EQ(wsa_error(), 997u);
    ASSERT_EQ(post_send(s, ov2, kData + 0x21000, 1000, 0x22, ev2), kSocketError);
    EXPECT_EQ(wsa_error(), 997u);
    settle();
    EXPECT_EQ(wait_event(ev1, 0), 258u);

    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(mgr_.cancel_overlapped_socket_io(static_cast<u32>(s), ov1, false, 0), 1u);
    EXPECT_EQ(wait_event(ev1, 1000), 0u);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(5));
    EXPECT_EQ(get_ptr(ov1) & 0xFFFFFFFFu, 0xC0000120u);
    EXPECT_EQ(wait_event(ev2, 0), 258u);

    const std::vector<u8> stream = read_exactly(peer, filled + 1000);
    ASSERT_EQ(stream.size(), filled + 1000);
    EXPECT_TRUE(std::all_of(stream.begin() + static_cast<std::ptrdiff_t>(filled), stream.end(),
                            [](u8 b) { return b == 0x22; }));
    EXPECT_EQ(wait_event(ev2, 2000), 0u);
    EXPECT_EQ(get_ptr(ov2) & 0xFFFFFFFFu, 0u);
    EXPECT_EQ(get_ptr(ov2 + ptr_size()), 1000u);
    ::close(peer);
}

// Learn WSASend: overlapped sends on a stream are sent in the order they were
// issued. Every send issued while one is pending queues behind it, many pend
// on one socket without a host thread each, and each completes with its full
// count once its bytes are on the stream.
TEST_P(Ws2MsgContractTest, PendingStreamSendsGoOutInIssueOrder) {
    int peer = -1;
    const u64 s = tcp_connected(&peer);
    ASSERT_GE(peer, 0);
    set_nonblocking(s);
    const size_t filled = fill_send_buffer(s, peer);
    constexpr u32 kCount = 64, kLen = 3000;
    auto ov_at = [](u32 i) { return kData + 0x40000 + i * 0x40; };
    auto data_at = [](u32 i) { return kData + 0x80000 + i * kLen; };
    std::mutex lock;
    std::condition_variable cv;
    std::vector<GuestAddr> order;
    mgr_.set_overlapped_completion_callback(
        [&](Handle, u32, GuestAddr ov, bool, u32, u32, bool) {
            std::lock_guard<std::mutex> g(lock);
            order.push_back(ov);
            cv.notify_all();
        });
    struct StopCompletions {
        Ws2Manager& mgr;
        ~StopCompletions() {
            mgr.shutdown_overlapped_socket_io();
            mgr.clear_overlapped_completion_callback();
        }
    } stop_completions{mgr_};

    const unsigned threads_before = host_thread_count();
    for (u32 i = 0; i < kCount; ++i) {
        ASSERT_EQ(post_send(s, ov_at(i), data_at(i), kLen, static_cast<u8>(i + 1), 0),
                  kSocketError) << i;
        EXPECT_EQ(wsa_error(), 997u) << i;
    }
    EXPECT_LE(host_thread_count(), threads_before + 1);

    const std::vector<u8> stream = read_exactly(peer, filled + kCount * kLen);
    ASSERT_EQ(stream.size(), filled + kCount * kLen);
    for (u32 i = 0; i < kCount; ++i) {
        const auto chunk = stream.begin() + static_cast<std::ptrdiff_t>(filled + i * kLen);
        EXPECT_TRUE(std::all_of(chunk, chunk + kLen, [i](u8 b) { return b == i + 1; })) << i;
    }
    {
        std::unique_lock<std::mutex> g(lock);
        ASSERT_TRUE(cv.wait_for(g, std::chrono::seconds(5),
                                [&] { return order.size() == kCount; }));
    }
    for (u32 i = 0; i < kCount; ++i) {
        EXPECT_EQ(order[i], ov_at(i)) << i;
        EXPECT_EQ(get_ptr(ov_at(i)) & 0xFFFFFFFFu, 0u) << i;
        EXPECT_EQ(get_ptr(ov_at(i) + ptr_size()), kLen) << i;
    }
    ::close(peer);
}

// Learn ConnectEx: with a send buffer the request completes once the
// connection is made and the data sent, with the count in lpdwBytesSent and
// InternalHigh. No probe row records a successful ConnectEx; the expected
// values are the provider's current behaviour.
TEST_P(Ws2MsgContractTest, ConnectExToListeningPortCompletesAfterInitialData) {
    const GuestAddr sa = kData + 0x10;
    const int listener = host_listener(sa);
    const u64 s = bound_tcp();
    const u64 ev = call("WSACreateEvent", {});
    const GuestAddr ov = kData + 0x3000, data = kData + 0x3400, sent = kData + 0x3800;
    for (u32 i = 0; i < 4 * ptr_size(); i += 4) (void)mem_.write_u32(ov + i, 0);
    put_ptr(ov + (is64() ? 24u : 16u), ev);
    (void)mem_.write_bytes(data, reinterpret_cast<const Byte*>("hello"), 5);
    (void)mem_.write_u32(sent, 0xAAAA);
    EXPECT_EQ(call("ConnectEx", {s, sa, 16, data, 5, sent, ov}), 0u);
    EXPECT_EQ(wsa_error(), 997u);
    const int peer = ::accept(listener, nullptr, nullptr);
    ASSERT_GE(peer, 0);
    EXPECT_EQ(wait_event(ev, 2000), 0u);
    EXPECT_EQ(get_ptr(ov) & 0xFFFFFFFFu, 0u);
    EXPECT_EQ(get_ptr(ov + ptr_size()), 5u);
    EXPECT_EQ(mem_.read_u32(sent).value(), 5u);
    const std::vector<u8> got = read_exactly(peer, 5);
    EXPECT_EQ(std::string(got.begin(), got.end()), "hello");
    ::close(peer);
    ::close(listener);
}

// ws2_ovres_probe connectex_refused_post (ok=0 err=997) and gor_refused
// (ok=0 err=10061 xfer=0x0 flags=0xbbbb internal=0xc0000236 internalhigh=0).
TEST_P(Ws2MsgContractTest, ConnectExToRefusedPortCompletesConnectionRefused) {
    const GuestAddr sa = kData + 0x10;
    ::close(host_listener(sa));
    const u64 s = bound_tcp();
    const u64 ev = call("WSACreateEvent", {});
    const GuestAddr ov = kData + 0x3000;
    for (u32 i = 0; i < 4 * ptr_size(); i += 4) (void)mem_.write_u32(ov + i, 0);
    put_ptr(ov + (is64() ? 24u : 16u), ev);
    EXPECT_EQ(call("ConnectEx", {s, sa, 16, 0, 0, 0, ov}), 0u);
    EXPECT_EQ(wsa_error(), 997u);
    EXPECT_EQ(wait_event(ev, 2000), 0u);
    const GuestAddr xfer = kData + 0x3100, flags = kData + 0x3104;
    (void)mem_.write_u32(xfer, 0xAAAA);
    (void)mem_.write_u32(flags, 0xBBBB);
    EXPECT_EQ(call("WSAGetOverlappedResult", {s, ov, xfer, 0, flags}), 0u);
    EXPECT_EQ(wsa_error(), 10061u);
    EXPECT_EQ(mem_.read_u32(xfer).value(), 0u);
    EXPECT_EQ(mem_.read_u32(flags).value(), 0xBBBBu);
    EXPECT_EQ(get_ptr(ov) & 0xFFFFFFFFu, 0xC0000236u);
    EXPECT_EQ(get_ptr(ov + ptr_size()), 0u);
}

// ws2_misc_probe acceptex_v4 (ok=0 err=997 local_len=16 remote_len=16): an
// AcceptEx with no receive data completes when a connection arrives, with no
// bytes, and the accepted socket carries the connection. Two AcceptEx pending
// on one listener take connections in the order they were issued.
TEST_P(Ws2MsgContractTest, AcceptExWithoutReceiveDataCompletesInIssueOrder) {
    in_port_t port = 0;
    const u64 l = guest_listener(&port);
    const u64 acc1 = call("socket", {2, 1, 6}), acc2 = call("socket", {2, 1, 6});
    const u64 ev1 = call("WSACreateEvent", {}), ev2 = call("WSACreateEvent", {});
    const GuestAddr ov1 = kData + 0x3000, ov2 = kData + 0x3400;
    post_accept(l, acc1, ov1, 0, ev1);
    post_accept(l, acc2, ov2, 0, ev2);
    settle();
    EXPECT_EQ(wait_event(ev1, 0), 258u);

    auto remote_port = [&](GuestAddr ov) {
        const GuestAddr la = kData + 0x3B00, ll = kData + 0x3B10, ra = kData + 0x3B20,
                        rl = kData + 0x3B30;
        call("GetAcceptExSockaddrs", {ov + 0x100, 0, 32, 32, la, ll, ra, rl});
        EXPECT_EQ(mem_.read_u32(ll).value(), 16u);
        EXPECT_EQ(mem_.read_u32(rl).value(), 16u);
        return static_cast<in_port_t>(mem_.read_u16(get_ptr(ra) + 2).value());
    };
    auto local_port = [](int fd) {
        sockaddr_in local{};
        socklen_t len = sizeof(local);
        (void)::getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len);
        return local.sin_port;
    };

    const int client1 = host_connect(port);
    EXPECT_EQ(wait_event(ev1, 2000), 0u);
    EXPECT_EQ(wait_event(ev2, 0), 258u);
    const GuestAddr xfer = kData + 0x3A00, flags = kData + 0x3A04;
    EXPECT_EQ(call("WSAGetOverlappedResult", {l, ov1, xfer, 0, flags}), 1u);
    EXPECT_EQ(mem_.read_u32(xfer).value(), 0u);
    EXPECT_EQ(remote_port(ov1), local_port(client1));

    const int client2 = host_connect(port);
    EXPECT_EQ(wait_event(ev2, 2000), 0u);
    EXPECT_EQ(call("WSAGetOverlappedResult", {l, ov2, xfer, 0, flags}), 1u);
    EXPECT_EQ(remote_port(ov2), local_port(client2));

    (void)mem_.write_bytes(kData + 0x4000, reinterpret_cast<const Byte*>("abc"), 3);
    EXPECT_EQ(call("send", {acc1, kData + 0x4000, 3, 0}), 3u);
    const std::vector<u8> got = read_exactly(client1, 3);
    EXPECT_EQ(std::string(got.begin(), got.end()), "abc");
    ::close(client1);
    ::close(client2);
}

// ws2_ovres_probe cancel / gor_cancelled: CancelIoEx completes an AcceptEx
// that accepted a connection and waits for its first data at once with
// STATUS_CANCELLED. The connection it accepted is closed, never handed to the
// accept socket. No probe row records what the peer sees; the expected
// values are the provider's current behaviour.
TEST_P(Ws2MsgContractTest, CancelledAcceptExWaitingForDataClosesItsConnection) {
    in_port_t port = 0;
    const u64 l = guest_listener(&port);
    const u64 acc = call("socket", {2, 1, 6});
    const u64 ev = call("WSACreateEvent", {});
    const GuestAddr ov = kData + 0x3000;
    post_accept(l, acc, ov, 16, ev);
    const int client = host_connect(port);
    settle();
    EXPECT_EQ(wait_event(ev, 0), 258u);
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(mgr_.cancel_overlapped_socket_io(static_cast<u32>(l), ov, false, 0), 1u);
    EXPECT_EQ(wait_event(ev, 1000), 0u);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(5));
    EXPECT_EQ(get_ptr(ov) & 0xFFFFFFFFu, 0xC0000120u);
    const timeval timeout{2, 0};
    (void)::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    char byte = 0;
    EXPECT_EQ(::recv(client, &byte, 1, 0), 0) << "the accepted connection is closed";
    ::close(client);
}

INSTANTIATE_TEST_SUITE_P(Bitness, Ws2MsgContractTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
