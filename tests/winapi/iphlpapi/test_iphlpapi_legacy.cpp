/// @file test_iphlpapi_legacy.cpp
/// @brief The older IP Helper tables, SendARP, route change requests and the
///        asynchronous pings, on x86 and x64.
///
/// Expected values: tools/oracle_probe/iphlp_legacy_probe.expected (x64) and
/// .x86.expected; the names in the comments are its lines. Pings stay on the
/// loopback interface: nobody answers for 127.0.0.2.

#include <gtest/gtest.h>

#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/core/thunk_registry.hpp>
#include <winapi/networking/iphlpapi/iphlpapi.hpp>
#include <winapi/networking/route_state.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/system/ntdll/heap/heap.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/system/ntdll/sync/sync.hpp>
#include <winapi/system/ntdll/thread/thread.hpp>
#include <winapi/system/ntdll/vm/memory.hpp>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr GuestAddr kStack = 0x80000, kData = 0x400000;
constexpr GuestAddr kSize = kData + 0x10, kOut = kData + 0x20, kText = kData + 0x40;
constexpr GuestAddr kOverlapped = kData + 0x80, kFrom = kData + 0xC0, kTo = kData + 0x100;
constexpr GuestAddr kReply = kData + 0x200, kTable = kData + 0x1000;
constexpr usize kDataSize = 0x100000;
constexpr u32 kLoopback = 0x0100007F, kSilent = 0x0200007F;
constexpr u32 kUntouched = 0xDEAD;

struct Routes final : networking::RouteState {
    networking::RouteTableResult query_routes(u16 family) override {
        requested = family;
        return table;
    }
    networking::BestRouteResult query_best_ipv4_route(u32, u32) override { return {}; }
    networking::RouteTableResult table;
    u16 requested = 0;
};

networking::RouteEntry route(u32 destination, u8 prefix, u32 next_hop, u32 metric) {
    networking::RouteEntry row;
    const auto put = [](sockaddr_storage& to, u32 address) {
        auto& in = reinterpret_cast<sockaddr_in&>(to);
        in.sin_family = AF_INET;
        in.sin_addr.s_addr = htonl(address);
    };
    put(row.destination, destination);
    put(row.next_hop, next_hop);
    row.prefix_length = prefix;
    row.index = 17;
    row.type = next_hop != 0 ? 4 : 3;
    row.protocol = next_hop != 0 ? 3 : 2;
    row.age = 9;
    row.legacy_metric = metric;
    row.alternate_metrics.fill(0xFFFFFFFFu);
    return row;
}

class IphlpapiLegacyTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        ASSERT_TRUE(memory.map_region(kData, kDataSize, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(kStack, 0x1000, MemoryProtection::ReadWrite).is_ok());
        if (wide()) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = kStack + 0x800;
        marshaler.attach_cpu(cpu);
        mgr = std::make_unique<IphlpapiManager>();
        mgr->set_heap_manager(&heap);
        mgr->set_notification_managers(handles, sync);
        mgr->set_guest_callbacks([](GuestAddr, const u64*, usize, bool) { return u64{0}; }, &threads);
        exports = create_iphlpapi_thunks(*mgr);
    }
    [[nodiscard]] static bool wide() { return GetParam(); }

    u64 call(const char* name, std::initializer_list<u64> values) {
        usize i = 0;
        for (const u64 v : values) {
            if (!wide()) EXPECT_TRUE(memory.write_u32(cpu.gpr.rsp + 4 + i * 4, static_cast<u32>(v)).is_ok());
            else if (i == 0) cpu.gpr.rcx = v;
            else if (i == 1) cpu.gpr.rdx = v;
            else if (i == 2) cpu.gpr.r8 = v;
            else if (i == 3) cpu.gpr.r9 = v;
            else EXPECT_TRUE(memory.write_u64(cpu.gpr.rsp + 8 + i * 8, v).is_ok());
            ++i;
        }
        for (auto& e : exports.entries) {
            if (e.name != name) continue;
            set_last_error(kUntouched);
            e.handler(marshaler);
            return wide() ? cpu.gpr.rax : (cpu.gpr.rax & 0xFFFFFFFFu);
        }
        ADD_FAILURE() << "missing export " << name;
        return ~u64{0};
    }
    u32 u32at(GuestAddr a) { return memory.read_u32(a).value_or(0xDEADBEEF); }
    u64 ptrat(GuestAddr a) { return wide() ? memory.read_u64(a).value_or(0) : u32at(a); }
    void put_ptr(GuestAddr a, u64 v) {
        if (wide()) (void)memory.write_u64(a, v); else (void)memory.write_u32(a, static_cast<u32>(v));
    }
    void fill(GuestAddr at, usize size, u8 value = 0xCC) {
        ASSERT_TRUE(memory.write_bytes(at, std::vector<u8>(size, value).data(), size).is_ok());
    }
    bool filled(GuestAddr at, usize size, u8 value = 0xCC) {
        std::vector<u8> bytes(size);
        return memory.read_bytes(at, bytes.data(), size).is_ok() &&
               std::ranges::all_of(bytes, [&](u8 b) { return b == value; });
    }
    std::string text(GuestAddr at) {
        std::string s;
        for (u8 c; s.size() < 64 && (c = memory.read_u8(at + s.size()).value_or(0)) != 0;) s.push_back(static_cast<char>(c));
        return s;
    }

    // --- pings ---
    [[nodiscard]] static u32 header() { return wide() ? 40 : 28; }
    [[nodiscard]] static u32 data_pointer() { return 16; }
    u64 ping(u64 handle, u64 event, u64 routine, u32 to, u32 reply_size = 512, u32 timeout = 2000) {
        (void)memory.write_bytes(kText, reinterpret_cast<const u8*>("hello"), 5);
        return call("IcmpSendEcho2", {handle, event, routine, 0x77, to, kText, 5, 0, kReply, reply_size, timeout});
    }
    void expect_reply4() {
        EXPECT_EQ(u32at(kReply), kLoopback);
        EXPECT_EQ(u32at(kReply + 4), 0u);
        EXPECT_EQ(memory.read_u16(kReply + 12).value(), 5u);
        EXPECT_EQ(ptrat(kReply + data_pointer()), kReply + header());
        EXPECT_EQ(text(kReply + header()).substr(0, 5), "hello");
    }
    void addresses6() {
        for (const GuestAddr at : {kFrom, kTo}) {
            fill(at, 28, 0);
            (void)memory.write_u16(at, 23);
        }
        (void)memory.write_u8(kTo + 8 + 15, 1);
    }
    u64 ping6(u64 handle, u64 event, u64 routine, u32 reply_size = 512) {
        (void)memory.write_bytes(kText, reinterpret_cast<const u8*>("hello"), 5);
        return call("Icmp6SendEcho2", {handle, event, routine, 0x77, kFrom, kTo, kText, 5, 0, kReply, reply_size, 2000});
    }
    void expect_reply6() {
        EXPECT_TRUE(filled(kReply, 6, 0));       // port and flow information
        EXPECT_EQ(memory.read_u8(kReply + 6 + 15).value(), 1u);
        EXPECT_EQ(u32at(kReply + 28), 0u);
        EXPECT_EQ(text(kReply + 36).substr(0, 5), "hello");
    }
    struct Routine { u64 function, context; u32 status; u64 information; };
    /// The completion routine that arrives on this thread.
    std::optional<Routine> routine() {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        std::optional<Routine> got;
        while (!got && std::chrono::steady_clock::now() < end) {
            (void)threads.drain_io_completion_apcs(
                ThreadManager::get_current_thread_id_static(),
                [&](GuestAddr pfn, u64 context, u64 block, u64, u64, u8) {
                    got = Routine{pfn, context, static_cast<u32>(ptrat(block)), ptrat(block + (wide() ? 8 : 4))};
                });
            if (!got) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return got;
    }

    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler marshaler{memory};
    VirtualMemoryManager vmm{memory};
    HandleTable handles;
    HeapManager heap{vmm, memory, handles};
    SyncManager sync{handles};
    ThreadManager threads{handles};
    std::unique_ptr<IphlpapiManager> mgr;
    DllExports exports;
};

// null_size, null_table_0, size_1, whole
TEST_P(IphlpapiLegacyTest, TablesCheckTheirSize) {
    Routes routes;
    routes.table = {networking::RouteStatus::Complete, {route(0, 0, 0x0A000001, 25)}};
    mgr->set_route_state(routes);
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0), udp = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = kLoopback;
    for (const int fd : {listener, udp}) ASSERT_EQ(::bind(fd, reinterpret_cast<sockaddr*>(&at), sizeof(at)), 0);
    ASSERT_EQ(::listen(listener, 1), 0);

    const struct { const char* name; u32 row; bool size_kept; } kTables[] = {
        {"GetTcpTable", 20, false}, {"GetUdpTable", 8, false},
        {"GetIpForwardTable", 56, true}, {"GetIpNetTable", 24, true}};
    for (const auto& t : kTables) {
        SCOPED_TRACE(t.name);
        EXPECT_EQ(call(t.name, {0, 0, 0}), 87u);
        EXPECT_EQ(get_last_error(), kUntouched);
        (void)memory.write_u32(kSize, 0);
        const u64 rc = call(t.name, {0, kSize, 0});
        if (rc == 232 && std::string_view(t.name) == "GetIpNetTable") continue;  // no neighbours
        ASSERT_EQ(rc, 122u);
        EXPECT_EQ(get_last_error(), 0u);
        const u32 need = u32at(kSize);
        ASSERT_GE(need, 4 + t.row);
        EXPECT_EQ((need - 4) % t.row, 0u);
        fill(kTable, 64);
        (void)memory.write_u32(kSize, 1);
        EXPECT_EQ(call(t.name, {kTable, kSize, 0}), 122u);
        EXPECT_GE(u32at(kSize), 4 + t.row);
        EXPECT_TRUE(filled(kTable, 64));
        constexpr u32 kRoom = kDataSize - 0x2000;
        (void)memory.write_u32(kSize, kRoom);
        ASSERT_EQ(call(t.name, {kTable, kSize, 1}), 0u);
        EXPECT_EQ(get_last_error(), 0u);
        const u32 bytes = 4 + u32at(kTable) * t.row;
        EXPECT_GT(bytes, 4u);
        EXPECT_EQ(u32at(kSize), t.size_kept ? kRoom : bytes);
    }

    // listener, udp: this process's own sockets are listed.
    const auto port = [](int fd) {
        sockaddr_in own{};
        socklen_t size = sizeof(own);
        (void)::getsockname(fd, reinterpret_cast<sockaddr*>(&own), &size);
        return static_cast<u32>(own.sin_port);
    };
    (void)memory.write_u32(kSize, kDataSize - 0x2000);
    ASSERT_EQ(call("GetTcpTable", {kTable, kSize, 0}), 0u);
    u32 found = 0;
    for (u32 i = 0; i < u32at(kTable); ++i) {
        const GuestAddr row = kTable + 4 + i * 20;
        if (u32at(row + 4) != kLoopback || u32at(row + 8) != port(listener)) continue;
        ++found;
        EXPECT_EQ(u32at(row), 2u);  // MIB_TCP_STATE_LISTEN
        EXPECT_EQ(u32at(row + 12), 0u);
        EXPECT_EQ(u32at(row + 16), 0u);
    }
    EXPECT_EQ(found, 1u);
    (void)memory.write_u32(kSize, kDataSize - 0x2000);
    ASSERT_EQ(call("GetUdpTable", {kTable, kSize, 0}), 0u);
    found = 0;
    for (u32 i = 0; i < u32at(kTable); ++i) {
        found += u32at(kTable + 4 + i * 8) == kLoopback && u32at(kTable + 8 + i * 8) == port(udp);
    }
    EXPECT_EQ(found, 1u);
    ::close(listener);
    ::close(udp);
}

// forward, default_row
TEST_P(IphlpapiLegacyTest, ForwardTableRows) {
    Routes routes;
    mgr->set_route_state(routes);
    routes.table = {networking::RouteStatus::Complete,
                    {route(0xC0000200, 24, 0, 281), route(0, 0, 0x0A000001, 25)}};
    const auto read = [&](bool order) {
        (void)memory.write_u32(kSize, 4 + 2 * 56);
        ASSERT_EQ(call("GetIpForwardTable", {kTable, kSize, order}), 0u);
        ASSERT_EQ(u32at(kTable), 2u);
    };
    read(true);
    EXPECT_EQ(routes.requested, 2u);
    const std::array<u32, 14> first{0, 0, 0, htonl(0x0A000001), 17, 4, 3, 9, 0, 25, 0, 0, 0, 0};
    const std::array<u32, 14> second{htonl(0xC0000200), htonl(0xFFFFFF00), 0, 0, 17, 3, 2, 9, 0, 281, 0, 0, 0, 0};
    for (usize i = 0; i < 14; ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(u32at(kTable + 4 + i * 4), first[i]);
        EXPECT_EQ(u32at(kTable + 60 + i * 4), second[i]);
    }
    read(false);  // the provider's order
    EXPECT_EQ(u32at(kTable + 4), second[0]);

    routes.table = {networking::RouteStatus::NoRoutes, {}};
    EXPECT_EQ(call("GetIpForwardTable", {kTable, kSize, 0}), 232u);
    routes.table = {networking::RouteStatus::Unavailable, {}};
    EXPECT_EQ(call("GetIpForwardTable", {kTable, kSize, 0}), 50u);
}

// The host keeps a route of its own for a while for each address it sent to.
TEST_P(IphlpapiLegacyTest, ForwardTableAfterALoopbackPing) {
    mgr->initialize_capsule_route_state();
    const auto read = [&] {
        (void)memory.write_u32(kSize, kDataSize - 0x2000);
        return call("GetIpForwardTable", {kTable, kSize, 0});
    };
    const u64 h = call("IcmpCreateFile", {});
    const u64 before = read();
    EXPECT_EQ(ping(h, 0, 0, kSilent, 512, 1), 0u);
    if (before != 0) GTEST_SKIP() << "the host's routes are not all known: " << before;
    EXPECT_EQ(read(), 0u);
}

// arp_*
TEST_P(IphlpapiLegacyTest, SendArp) {
    u32 own = 0;
    std::vector<u8> mac;
    ifaddrs* list = nullptr;
    ASSERT_EQ(::getifaddrs(&list), 0);
    for (const auto* a = list; a != nullptr && own == 0; a = a->ifa_next) {
        if (a->ifa_addr == nullptr || a->ifa_addr->sa_family != AF_INET ||
            (a->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) != 0) continue;
        for (const auto* l = list; l != nullptr; l = l->ifa_next) {
            if (l->ifa_addr == nullptr || l->ifa_addr->sa_family != AF_LINK ||
                std::strcmp(l->ifa_name, a->ifa_name) != 0) continue;
            const auto* dl = reinterpret_cast<const sockaddr_dl*>(l->ifa_addr);
            if (dl->sdl_alen != 6) continue;
            own = reinterpret_cast<const sockaddr_in*>(a->ifa_addr)->sin_addr.s_addr;
            const auto* bytes = reinterpret_cast<const u8*>(LLADDR(dl));
            mac.assign(bytes, bytes + 6);
        }
    }
    ::freeifaddrs(list);
    const auto arp = [&](u32 to, u32 from, u32 capacity, u32 rc, u32 length) {
        fill(kOut, 8);
        (void)memory.write_u32(kSize, capacity);
        EXPECT_EQ(call("SendARP", {to, from, kOut, kSize}), rc);
        EXPECT_EQ(u32at(kSize), length);
        EXPECT_TRUE(filled(kOut + length, 8 - length));
    };
    arp(kLoopback, 0, 6, 0, 0);                  // arp_loopback
    arp(0, 0, 6, 87, 0);                         // arp_zero
    arp(htonl(0xC0000201), 0, 6, 67, 0);         // arp_off_link
    if (own == 0) GTEST_SKIP() << "no interface with an IPv4 and a link address";
    arp(own, htonl(0xC6336401), 6, 0, 6);        // the own address needs no question
    for (const u32 capacity : {6u, 8u}) {        // arp_own, arp_long
        arp(own, 0, capacity, 0, 6);
        for (usize i = 0; i < 6; ++i) EXPECT_EQ(memory.read_u8(kOut + i).value(), mac[i]);
    }
    arp(own, 0, 4, 111, 0);                      // arp_short
}

// number, number_null, unicast_*, unicast, loopback4, loopback6
TEST_P(IphlpapiLegacyTest, InterfaceCountAndOwnAddresses) {
    (void)memory.write_u32(kSize, kDataSize - 0x2000);
    ASSERT_EQ(call("GetIfTable", {kTable, kSize, 0}), 0u);
    ASSERT_EQ(call("GetNumberOfInterfaces", {kOut}), 0u);
    EXPECT_EQ(u32at(kOut), u32at(kTable));
    EXPECT_EQ(call("GetNumberOfInterfaces", {0}), 87u);

    EXPECT_EQ(call("GetUnicastIpAddressTable", {0, 0}), 87u);
    put_ptr(kOut, 0xCC);
    EXPECT_EQ(call("GetUnicastIpAddressTable", {99, kOut}), 87u);
    EXPECT_EQ(ptrat(kOut), 0xCCu);
    for (const u32 family : {0u, 2u, 23u}) {
        SCOPED_TRACE(family);
        ASSERT_EQ(call("GetUnicastIpAddressTable", {family, kOut}), 0u);
        const GuestAddr table = ptrat(kOut);
        u32 loop4 = 0, loop6 = 0;
        bool six_seen = false;
        for (u32 i = 0; i < u32at(table); ++i) {
            const GuestAddr row = table + 8 + i * 80;
            const u16 each = memory.read_u16(row).value();
            EXPECT_TRUE(family == 0 ? each == 2 || each == 23 : each == family);
            EXPECT_FALSE(each == 2 && six_seen);  // v4_first
            six_seen |= each == 23;
            EXPECT_EQ(memory.read_u16(row + 2).value(), 0u);
            (void)memory.write_u32(kFrom, u32at(row + 40));
            ASSERT_EQ(call("ConvertInterfaceIndexToLuid", {u32at(row + 40), kFrom}), 0u);
            EXPECT_EQ(memory.read_u64(kFrom).value(), memory.read_u64(row + 32).value());
            EXPECT_NE(memory.read_u64(row + 72).value(), 0u);
            const bool four = each == 2 && u32at(row + 4) == kLoopback;
            const bool six = each == 23 && filled(row + 8, 15, 0) && memory.read_u8(row + 23).value() == 1;
            loop4 += four;
            loop6 += six;
            if (!four && !six) continue;
            EXPECT_EQ(u32at(row + 44), 2u);
            EXPECT_EQ(u32at(row + 48), 2u);
            EXPECT_EQ(u32at(row + 52), 0xFFFFFFFFu);
            EXPECT_EQ(u32at(row + 56), 0xFFFFFFFFu);
            EXPECT_EQ(memory.read_u8(row + 60).value(), four ? 8u : 128u);
            EXPECT_EQ(memory.read_u8(row + 61).value(), 0u);
            EXPECT_EQ(u32at(row + 64), 4u);
            EXPECT_EQ(u32at(row + 68), 0u);
        }
        EXPECT_EQ(loop4, family == 23 ? 0u : 1u);
        EXPECT_EQ(loop6, family == 2 ? 0u : 1u);
        (void)call("FreeMibTable", {table});
    }
}

// per_*
TEST_P(IphlpapiLegacyTest, PerAdapterInfo) {
    const u32 size = wide() ? 64 : 52, list = wide() ? 16 : 12;
    (void)memory.write_u32(kSize, 0);
    EXPECT_EQ(call("GetPerAdapterInfo", {1, 0, kSize}), 111u);
    EXPECT_GE(u32at(kSize), size);
    fill(kTable, 256);
    (void)memory.write_u32(kSize, 0x10000);
    ASSERT_EQ(call("GetPerAdapterInfo", {1, kTable, kSize}), 0u);  // per_loopback
    EXPECT_EQ(u32at(kTable), 1u);
    EXPECT_EQ(u32at(kTable + 4), 0u);
    EXPECT_EQ(ptrat(kTable + 8), 0u);
    EXPECT_EQ(text(kTable + list + (wide() ? 8 : 4)), "");
    EXPECT_EQ(call("GetPerAdapterInfo", {9999, kTable, kSize}), 232u);
    EXPECT_EQ(call("GetPerAdapterInfo", {1, kTable, 0}), 87u);
}

// route_change, route_cancel, route_null_handle
TEST_P(IphlpapiLegacyTest, RouteChangeRequest) {
    const Handle event = sync.create_event(true, false, "");
    fill(kOverlapped, 32, 0);
    put_ptr(kOverlapped + (wide() ? 24 : 16), event);
    put_ptr(kOut, 0xCC);
    for (const GuestAddr out : {kOut, GuestAddr{0}}) {
        ASSERT_EQ(call("NotifyRouteChange", {out, kOverlapped}), 997u);
        EXPECT_NE(ptrat(kOut), 0xCCu);
        EXPECT_NE(sync.wait_for_single_object(event, 0), WAIT_OBJECT_0);
        EXPECT_EQ(call("CancelIPChangeNotify", {kOverlapped}), 1u);
        EXPECT_EQ(sync.wait_for_single_object(event, 1000), WAIT_OBJECT_0);
        EXPECT_EQ(static_cast<u32>(ptrat(kOverlapped)), 0xC0000120u);
    }
}

// echo2_*, echo2ex_*, parse_*
TEST_P(IphlpapiLegacyTest, Ping) {
    const u64 h = call("IcmpCreateFile", {});
    ASSERT_NE(h, wide() ? ~u64{0} : u64{0xFFFFFFFF});
    const Handle event = sync.create_event(true, false, "");
    fill(kReply, 512);
    EXPECT_EQ(ping(h, 0, 0, kLoopback), 1u);  // echo2_sync
    EXPECT_EQ(get_last_error(), 0u);
    expect_reply4();

    fill(kReply, 512);
    EXPECT_EQ(ping(h, event, 0, kLoopback), 0u);  // echo2_event
    EXPECT_EQ(get_last_error(), 997u);
    ASSERT_EQ(sync.wait_for_single_object(event, 3000), WAIT_OBJECT_0);
    EXPECT_EQ(call("IcmpParseReplies", {kReply, 512}), 1u);
    EXPECT_EQ(get_last_error(), kUntouched);
    expect_reply4();
    EXPECT_EQ(call("IcmpParseReplies", {kReply, 512}), 0u);  // parse_again

    fill(kReply, 512);
    EXPECT_EQ(ping(h, 0, 0x500000, kLoopback), 0u);  // echo2_apc
    EXPECT_EQ(get_last_error(), 997u);
    auto done = routine();
    ASSERT_TRUE(done);
    EXPECT_EQ(done->function, 0x500000u);
    EXPECT_EQ(done->context, 0x77u);
    EXPECT_EQ(done->status, 0u);
    EXPECT_EQ(done->information, header() + 5);
    EXPECT_EQ(call("IcmpParseReplies", {kReply, 512}), 1u);
    expect_reply4();

    (void)sync.reset_event(event);
    EXPECT_EQ(ping(h, event, 0x500000, kLoopback), 0u);  // echo2_both: the event only
    ASSERT_EQ(sync.wait_for_single_object(event, 3000), WAIT_OBJECT_0);
    EXPECT_EQ(threads.drain_io_completion_apcs(ThreadManager::get_current_thread_id_static(),
                                               [](GuestAddr, u64, u64, u64, u64, u8) {}), 0u);

    (void)sync.reset_event(event);
    EXPECT_EQ(ping(h, event, 0, kLoopback, 8), 0u);  // echo2_short_reply
    EXPECT_EQ(get_last_error(), 87u);
    EXPECT_NE(sync.wait_for_single_object(event, 20), WAIT_OBJECT_0);
    EXPECT_EQ(ping(h, 0, 0x500000, kLoopback, header()), 0u);  // echo2_no_room_apc
    EXPECT_EQ(get_last_error(), 997u);
    done = routine();
    ASSERT_TRUE(done);
    EXPECT_EQ(done->status, 0xC0000023u);
    EXPECT_EQ(done->information, header());
    EXPECT_EQ(call("IcmpParseReplies", {kReply, header()}), 0u);
    EXPECT_EQ(get_last_error(), 11050u);

    EXPECT_EQ(ping(h, 0, 0x500000, kSilent, 512, 50), 0u);  // silent_apc
    done = routine();
    ASSERT_TRUE(done);
    EXPECT_EQ(done->status, 0x102u);
    EXPECT_EQ(done->information, header());
    EXPECT_EQ(call("IcmpParseReplies", {kReply, 512}), 0u);
    EXPECT_EQ(get_last_error(), 11010u);
    fill(kReply, 512, 0);
    EXPECT_EQ(call("IcmpParseReplies", {kReply, 512}), 0u);  // parse_empty
    EXPECT_EQ(get_last_error(), 0u);

    const auto from = [&](u32 source) {
        return call("IcmpSendEcho2Ex", {h, 0, 0, 0, source, kLoopback, kText, 5, 0, kReply, 512, 2000});
    };
    EXPECT_EQ(from(kLoopback), 1u);  // echo2ex_sync
    expect_reply4();
    EXPECT_EQ(from(htonl(0xC6336401)), 0u);  // echo2ex_bad_source
    EXPECT_EQ(get_last_error(), 1214u);

    // silent_close: closing waits for the request.
    (void)sync.reset_event(event);
    EXPECT_EQ(ping(h, event, 0, kSilent, 512, 100), 0u);
    EXPECT_EQ(call("IcmpCloseHandle", {h}), 1u);
    EXPECT_EQ(sync.wait_for_single_object(event, 0), WAIT_OBJECT_0);
    EXPECT_EQ(ping(h, 0, 0, kLoopback), 0u);
}

// v6_*
TEST_P(IphlpapiLegacyTest, PingIpv6) {
    const u64 h = call("Icmp6CreateFile", {});
    ASSERT_NE(h, wide() ? ~u64{0} : u64{0xFFFFFFFF});
    const Handle event = sync.create_event(true, false, "");
    addresses6();
    fill(kReply, 512);
    EXPECT_EQ(ping6(h, 0, 0), 1u);
    EXPECT_EQ(get_last_error(), 0u);
    expect_reply6();
    fill(kReply, 512);
    EXPECT_EQ(ping6(h, event, 0), 0u);
    EXPECT_EQ(get_last_error(), 997u);
    ASSERT_EQ(sync.wait_for_single_object(event, 3000), WAIT_OBJECT_0);
    for (int i = 0; i < 2; ++i) {  // v6_event, v6_parse_again
        EXPECT_EQ(call("Icmp6ParseReplies", {kReply, 512}), 1u);
        EXPECT_EQ(get_last_error(), kUntouched);
    }
    expect_reply6();
    EXPECT_EQ(ping6(h, 0, 0x500000), 0u);  // v6_apc
    const auto done = routine();
    ASSERT_TRUE(done);
    EXPECT_EQ(done->status, 0u);
    EXPECT_EQ(done->information, 41u);
    fill(kReply, 512);
    EXPECT_EQ(call("Icmp6ParseReplies", {kReply, 512}), 0u);  // v6_parse_garbage
    EXPECT_EQ(ping6(h, 0, 0, 8), 0u);
    EXPECT_EQ(get_last_error(), 87u);
    EXPECT_EQ(ping6(h, 0, 0, 36), 0u);
    EXPECT_EQ(get_last_error(), 11050u);
    EXPECT_EQ(call("IcmpCloseHandle", {h}), 1u);
}

// A process may end while a request waits for its answer.
TEST_P(IphlpapiLegacyTest, EndingWhileAPingWaits) {
    const u64 h = call("IcmpCreateFile", {});
    const Handle event = sync.create_event(true, false, "");
    fill(kReply, 512);
    ASSERT_EQ(ping(h, event, 0, kSilent, 512, 60000), 0u);
    ASSERT_EQ(get_last_error(), 997u);
    const auto start = std::chrono::steady_clock::now();
    exports = {};
    mgr.reset();
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5));
    EXPECT_NE(sync.wait_for_single_object(event, 0), WAIT_OBJECT_0);
    EXPECT_TRUE(filled(kReply, 512));
}

INSTANTIATE_TEST_SUITE_P(BothBitness, IphlpapiLegacyTest, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

} // namespace
