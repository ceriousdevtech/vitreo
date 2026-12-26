/// @file test_net_staples.cpp
/// @brief dnsapi / iphlpapi / wininet / winhttp exports the Wine-staples
///        payload apps import. Expected values come from
///        tests/oracle_data/net_staples_probe{32,64}.expected
///        (tools/oracle_probe/net_staples_probe.c, run on Windows 11).

#include <gtest/gtest.h>

#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/networking/dnsapi/dnsapi.hpp>
#include <winapi/networking/dnsapi/dns_wire.hpp>
#include <winapi/networking/iphlpapi/iphlpapi.hpp>
#include <winapi/networking/wininet/wininet.hpp>
#include <winapi/networking/winhttp/winhttp.hpp>
#include <winapi/system/ntdll/error/error.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

/// Calls exports with the x86 stdcall or x64 Microsoft convention.
class NetFixture : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr STACK_BASE = 0x80000;
    static constexpr GuestAddr DATA = 0x10000;

    void SetUp() override {
        ASSERT_TRUE(memory.map_region(DATA, 0x10000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(STACK_BASE, 0x1000, MemoryProtection::ReadWrite).is_ok());
        if (x64()) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = STACK_BASE + 0x800;
        marshaler.attach_cpu(cpu);
    }
    bool x64() const { return GetParam(); }
    u32 P() const { return x64() ? 8 : 4; }

    u64 call(DllExports& exports, const char* name, std::initializer_list<u64> args) {
        usize i = 0;
        for (u64 v : args) {
            if (x64()) {
                switch (i) {
                case 0: cpu.gpr.rcx = v; break;
                case 1: cpu.gpr.rdx = v; break;
                case 2: cpu.gpr.r8 = v; break;
                case 3: cpu.gpr.r9 = v; break;
                default: (void)memory.write_u64(cpu.gpr.rsp + 8 + 8 * i, v); break;
                }
            } else {
                (void)memory.write_u32(cpu.gpr.rsp + 4 + 4 * i, static_cast<u32>(v));
            }
            ++i;
        }
        for (auto& e : exports.entries) {
            if (e.name == name) {
                e.handler(marshaler);
                return x64() ? cpu.gpr.rax : static_cast<u32>(cpu.gpr.rax);
            }
        }
        ADD_FAILURE() << "no export " << name;
        return ~0ull;
    }
    u64 ptr(GuestAddr at) { return x64() ? memory.read_u64(at).value_or(0) : memory.read_u32(at).value_or(0); }
    void wstr(GuestAddr at, const std::u16string& s) {
        for (usize i = 0; i < s.size(); ++i) (void)memory.write_u16(at + i * 2, s[i]);
        (void)memory.write_u16(at + s.size() * 2, 0);
    }
    std::u16string rwstr(GuestAddr at) {
        std::u16string out;
        for (u32 i = 0; i < 4096; ++i) {
            const u16 c = memory.read_u16(at + i * 2).value_or(0);
            if (!c) break;
            out.push_back(static_cast<char16_t>(c));
        }
        return out;
    }

    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler marshaler{memory};
};

/// The probe's DNS message builder (net_staples_probe.c build_response).
struct MessageBuilder {
    std::vector<u8> msg;
    void b8(unsigned v) { msg.push_back(static_cast<u8>(v)); }
    void b16(unsigned v) { b8(v >> 8); b8(v & 0xff); }
    void b32(unsigned v) { b16(v >> 16); b16(v & 0xffff); }
    void name(const std::string& dotted) {
        usize s = 0;
        while (s < dotted.size()) {
            usize e = dotted.find('.', s);
            if (e == std::string::npos) e = dotted.size();
            b8(static_cast<unsigned>(e - s));
            for (usize i = s; i < e; ++i) b8(static_cast<u8>(dotted[i]));
            s = e + 1;
        }
        b8(0);
    }
    usize rr(const std::string& owner, unsigned type, unsigned ttl) {
        name(owner); b16(type); b16(1); b32(ttl);
        const usize at = msg.size();
        b16(0);
        return at;
    }
    void end(usize at) {
        const usize l = msg.size() - at - 2;
        msg[at] = static_cast<u8>(l >> 8);
        msg[at + 1] = static_cast<u8>(l);
    }
    /// DNS_BYTE_FLIP_HEADER_COUNTS.
    void flip() { for (usize i = 4; i < 12; i += 2) std::swap(msg[i], msg[i + 1]); }

    static MessageBuilder full_response() {
        MessageBuilder b;
        b.b16(0x1234); b.b16(0x8180); b.b16(1); b.b16(11); b.b16(1); b.b16(2);
        b.name("test.example"); b.b16(1); b.b16(1);
        usize at;
        at = b.rr("test.example", 1, 300); b.b8(1); b.b8(2); b.b8(3); b.b8(4); b.end(at);
        at = b.rr("test.example", 28, 301); b.b16(0x2001); b.b16(0x0db8); for (int i = 0; i < 5; ++i) b.b16(0); b.b16(1); b.end(at);
        at = b.rr("test.example", 5, 302); b.b8(5); for (char c : std::string("alias")) b.b8(static_cast<u8>(c)); b.b16(0xC000 | 17); b.end(at);
        at = b.rr("test.example", 15, 303); b.b16(10); b.name("mail.example"); b.end(at);
        at = b.rr("test.example", 16, 304); b.b8(5); for (char c : std::string("hello")) b.b8(static_cast<u8>(c)); b.b8(0); b.b8(5); for (char c : std::string("world")) b.b8(static_cast<u8>(c)); b.end(at);
        at = b.rr("_sip._tcp.example", 33, 305); b.b16(1); b.b16(2); b.b16(5060); b.name("sip.example"); b.end(at);
        at = b.rr("4.3.2.1.in-addr.arpa", 12, 306); b.name("ptr.example"); b.end(at);
        at = b.rr("test.example", 2, 307); b.name("ns.example"); b.end(at);
        at = b.rr("example", 6, 308); b.name("ns.example"); b.name("admin.example"); b.b32(1); b.b32(2); b.b32(3); b.b32(4); b.b32(5); b.end(at);
        at = b.rr("test.example", 0x1234, 309); b.b8('a'); b.b8('b'); b.b8('c'); b.end(at);
        at = b.rr("test.example", 10, 310); b.b8(9); b.b8(8); b.b8(7); b.b8(6); b.end(at);
        at = b.rr("example", 2, 400); b.name("ns1.example"); b.end(at);
        at = b.rr("ns1.example", 1, 500); b.b8(5); b.b8(6); b.b8(7); b.b8(8); b.end(at);
        b.name(""); b.b16(41); b.b16(4096); b.b32(0); b.b16(0);
        return b;
    }
};

// -----------------------------------------------------------------------------
// dnsapi
// -----------------------------------------------------------------------------

class DnsStaples : public NetFixture {
protected:
    void SetUp() override {
        NetFixture::SetUp();
        exports = create_dnsapi_thunks(dns);
    }
    struct Rec {
        u16 type; u16 len; u32 flags; u32 ttl; u32 reserved; std::u16string name;
        GuestAddr data;
    };
    std::vector<Rec> list(GuestAddr head) {
        std::vector<Rec> out;
        for (GuestAddr r = head; r != 0 && out.size() < 64; r = ptr(r)) {
            Rec x{};
            x.name = rwstr(ptr(r + P()));
            x.type = memory.read_u16(r + 2 * P()).value_or(0);
            x.len = memory.read_u16(r + 2 * P() + 2).value_or(0);
            x.flags = memory.read_u32(r + 2 * P() + 4).value_or(0);
            x.ttl = memory.read_u32(r + 2 * P() + 8).value_or(0);
            x.reserved = memory.read_u32(r + 2 * P() + 12).value_or(0);
            x.data = r + 2 * P() + 16;
            out.push_back(x);
        }
        return out;
    }
    u32 extract(const std::vector<u8>& msg, GuestAddr out, u16 length) {
        (void)memory.write_bytes(DATA + 0x2000, msg.data(), msg.size());
        return static_cast<u32>(call(exports, "DnsExtractRecordsFromMessage_W", {DATA + 0x2000, length, out}));
    }
    DnsapiManager dns;
    DllExports exports;
};

TEST_P(DnsStaples, ExtractFullMessageMatchesWindows) {
    auto b = MessageBuilder::full_response();
    b.flip();
    const GuestAddr out = DATA + 0x100;
    (void)memory.write_u64(out, 1);
    set_last_error(0xDEAD);
    ASSERT_EQ(extract(b.msg, out, static_cast<u16>(b.msg.size())), 0u);
    EXPECT_EQ(get_last_error(), 87u);   // probe: err=00000057
    const auto recs = list(ptr(out));
    // Probe order: CNAME first, the NULL record dropped, then message order.
    const std::vector<u16> types = {5, 1, 28, 15, 16, 33, 12, 2, 6, 0x1234, 2, 1, 41};
    ASSERT_EQ(recs.size(), types.size());
    for (usize i = 0; i < types.size(); ++i) EXPECT_EQ(recs[i].type, types[i]) << i;
    // wDataLength (x64 / x86 columns of the probe).
    const std::vector<u16> len64 = {36, 4, 16, 42, 32, 40, 32, 30, 90, 3, 32, 4, 4};
    const std::vector<u16> len32 = {32, 4, 16, 34, 16, 36, 28, 26, 78, 3, 28, 4, 4};
    for (usize i = 0; i < types.size(); ++i) EXPECT_EQ(recs[i].len, x64() ? len64[i] : len32[i]) << i;
    EXPECT_EQ(recs[0].flags, 0x2009u);
    EXPECT_EQ(recs[9].flags, 0x12009u);   // unknown type
    EXPECT_EQ(recs[10].flags, 0x200Au);   // authority
    EXPECT_EQ(recs[11].flags, 0x200Bu);   // additional
    EXPECT_EQ(recs[0].reserved, 1u);      // class IN
    EXPECT_EQ(recs[12].reserved, 4096u);  // OPT payload size
    EXPECT_EQ(recs[12].name, u".");
    EXPECT_EQ(recs[0].name, u"test.example");
    EXPECT_EQ(rwstr(ptr(recs[0].data)), u"alias.example");
    EXPECT_EQ(recs[1].ttl, 300u);
    EXPECT_EQ(memory.read_u32(recs[1].data).value_or(0), 0x04030201u);
    // MX: pNameExchange, wPreference.
    EXPECT_EQ(rwstr(ptr(recs[3].data)), u"mail.example");
    EXPECT_EQ(memory.read_u16(recs[3].data + P()).value_or(0), 10u);
    // TXT: three strings, the middle one empty.
    EXPECT_EQ(memory.read_u32(recs[4].data).value_or(0), 3u);
    EXPECT_EQ(rwstr(ptr(recs[4].data + P())), u"hello");
    EXPECT_EQ(rwstr(ptr(recs[4].data + 2 * P())), u"");
    EXPECT_EQ(rwstr(ptr(recs[4].data + 3 * P())), u"world");
    // SRV.
    EXPECT_EQ(rwstr(ptr(recs[5].data)), u"sip.example");
    EXPECT_EQ(memory.read_u16(recs[5].data + P()).value_or(0), 1u);
    EXPECT_EQ(memory.read_u16(recs[5].data + P() + 2).value_or(0), 2u);
    EXPECT_EQ(memory.read_u16(recs[5].data + P() + 4).value_or(0), 5060u);
    // SOA numbers.
    for (u32 i = 0; i < 5; ++i) EXPECT_EQ(memory.read_u32(recs[8].data + 2 * P() + i * 4).value_or(0), i + 1);
    EXPECT_EQ(rwstr(ptr(recs[8].data + P())), u"admin.example");
    (void)call(exports, "DnsRecordListFree", {ptr(out), 1});
}

TEST_P(DnsStaples, ExtractStatusesMatchWindows) {
    const GuestAddr out = DATA + 0x100;
    auto b = MessageBuilder::full_response();
    // Counts in network order: DNS_ERROR_BAD_PACKET, *ppRecord NULL.
    (void)memory.write_u64(out, 1);
    EXPECT_EQ(extract(b.msg, out, static_cast<u16>(b.msg.size())), 9502u);
    EXPECT_EQ(ptr(out), 0u);
    b.flip();
    // Cut into the additional section: the sections before it stay, without
    // the CNAME (probe truncated-by-1: 10 records).
    EXPECT_EQ(extract(b.msg, out, static_cast<u16>(b.msg.size() - 1)), 9502u);
    EXPECT_EQ(list(ptr(out)).size(), 10u);
    EXPECT_EQ(list(ptr(out))[0].type, 1u);
    // Header only / 11 bytes / 0 bytes: ERROR_INVALID_PARAMETER, untouched.
    (void)memory.write_u64(out, 1);
    if (!x64()) (void)memory.write_u32(out, 1);
    EXPECT_EQ(extract(b.msg, out, 12), 87u);
    EXPECT_EQ(ptr(out), 1u);
    EXPECT_EQ(extract(b.msg, out, 0), 87u);
    // RCODEs.
    for (unsigned rcode : {2u, 3u, 5u}) {
        MessageBuilder e;
        e.b16(0x1234); e.b16(0x8180 | rcode); e.b16(1); e.b16(0); e.b16(0); e.b16(0);
        e.name("test.example"); e.b16(1); e.b16(1);
        e.flip();
        EXPECT_EQ(extract(e.msg, out, static_cast<u16>(e.msg.size())), 9000u + rcode);
        EXPECT_EQ(ptr(out), 0u);
    }
    // No records at all with NOERROR: BAD_PACKET.
    MessageBuilder none;
    none.b16(1); none.b16(0x8180); none.b16(1); none.b16(0); none.b16(0); none.b16(0);
    none.name("test.example"); none.b16(1); none.b16(1);
    none.flip();
    EXPECT_EQ(extract(none.msg, out, static_cast<u16>(none.msg.size())), 9502u);
    // A record with three data bytes: ERROR_INVALID_DATA.
    MessageBuilder bad;
    bad.b16(1); bad.b16(0x8180); bad.b16(0); bad.b16(1); bad.b16(0); bad.b16(0);
    usize at = bad.rr("x.example", 1, 1); bad.b8(1); bad.b8(2); bad.b8(3); bad.end(at);
    bad.flip();
    EXPECT_EQ(extract(bad.msg, out, static_cast<u16>(bad.msg.size())), 13u);
    EXPECT_EQ(ptr(out), 0u);
    // Only a NULL record: success with no record.
    MessageBuilder null_only;
    null_only.b16(1); null_only.b16(0x8180); null_only.b16(0); null_only.b16(1); null_only.b16(0); null_only.b16(0);
    at = null_only.rr("x.example", 10, 4); null_only.b8(1); null_only.b8(2); null_only.end(at);
    null_only.flip();
    EXPECT_EQ(extract(null_only.msg, out, static_cast<u16>(null_only.msg.size())), 0u);
    EXPECT_EQ(ptr(out), 0u);
    // A compression pointer to itself: BAD_PACKET.
    MessageBuilder loop;
    loop.b16(1); loop.b16(0x8180); loop.b16(0); loop.b16(1); loop.b16(0); loop.b16(0);
    loop.b16(0xC000 | 12); loop.b16(1); loop.b16(1); loop.b32(1); loop.b16(4); loop.b32(0x01020304);
    loop.flip();
    EXPECT_EQ(extract(loop.msg, out, static_cast<u16>(loop.msg.size())), 9502u);
    // TXT string running past its data: one empty string.
    MessageBuilder over;
    over.b16(1); over.b16(0x8180); over.b16(0); over.b16(1); over.b16(0); over.b16(0);
    at = over.rr("x.example", 16, 1); over.b8(9); over.b8('a'); over.b8('b'); over.end(at);
    over.flip();
    ASSERT_EQ(extract(over.msg, out, static_cast<u16>(over.msg.size())), 0u);
    const auto recs = list(ptr(out));
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(memory.read_u32(recs[0].data).value_or(0), 1u);
    EXPECT_EQ(rwstr(ptr(recs[0].data + P())), u"");
}

TEST_P(DnsStaples, ExtractOrderingPutsAnswerCnamesFirst) {
    MessageBuilder b;
    b.b16(1); b.b16(0x8180); b.b16(0); b.b16(7); b.b16(0); b.b16(0);
    usize at;
    at = b.rr("x.example", 1, 1); b.b32(0x01010101); b.end(at);
    at = b.rr("x.example", 5, 2); b.name("y.example"); b.end(at);
    at = b.rr("x.example", 1, 3); b.b32(0x02020202); b.end(at);
    at = b.rr("x.example", 10, 4); b.b8(1); b.b8(2); b.end(at);
    at = b.rr("x.example", 16, 5); b.b8(2); b.b8('h'); b.b8('i'); b.end(at);
    at = b.rr("z.example", 1, 6); b.b32(0x03030303); b.end(at);
    at = b.rr("y.example", 5, 7); b.name("w.example"); b.end(at);
    b.flip();
    const GuestAddr out = DATA + 0x100;
    ASSERT_EQ(extract(b.msg, out, static_cast<u16>(b.msg.size())), 0u);
    const auto recs = list(ptr(out));
    std::vector<u32> ttls;
    for (const auto& r : recs) ttls.push_back(r.ttl);
    EXPECT_EQ(ttls, (std::vector<u32>{2, 7, 1, 3, 5, 6}));   // probe "extract ordering"
}

TEST_P(DnsStaples, ExtractKeyAndTlsaLayouts) {
    const GuestAddr out = DATA + 0x100;
    for (unsigned type : {25u, 52u, 99u}) {
        MessageBuilder b;
        b.b16(1); b.b16(0x8180); b.b16(0); b.b16(1); b.b16(0); b.b16(0);
        usize at = b.rr("x.example", type, 9);
        for (int k = 0; k < 12; ++k) b.b8(static_cast<unsigned>(k + 1));
        b.end(at);
        b.flip();
        ASSERT_EQ(extract(b.msg, out, static_cast<u16>(b.msg.size())), 0u) << type;
        const auto recs = list(ptr(out));
        ASSERT_EQ(recs.size(), 1u);
        std::vector<u8> data(recs[0].len);
        (void)memory.read_bytes(recs[0].data, data.data(), data.size());
        // Probe "extract type=25/52/99" data bytes.
        if (type == 25) EXPECT_EQ(data, (std::vector<u8>{2, 1, 3, 4, 8, 0, 0, 0, 5, 6, 7, 8, 9, 10, 11, 12}));
        if (type == 52) EXPECT_EQ(data, (std::vector<u8>{1, 2, 3, 0, 9, 0, 0, 0, 0, 4, 5, 6, 7, 8, 9, 10, 11, 12}));
        if (type == 99) {
            EXPECT_EQ(data, (std::vector<u8>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12}));
            EXPECT_EQ(recs[0].flags, 0x12009u);
        }
    }
    // Types whose data has a structure the garbage does not fit: 13.
    for (unsigned type : {14u, 17u, 18u, 35u, 39u}) {
        MessageBuilder b;
        b.b16(1); b.b16(0x8180); b.b16(0); b.b16(1); b.b16(0); b.b16(0);
        usize at = b.rr("x.example", type, 9);
        for (int k = 0; k < 12; ++k) b.b8(static_cast<unsigned>(k + 1));
        b.end(at);
        b.flip();
        EXPECT_EQ(extract(b.msg, out, static_cast<u16>(b.msg.size())), 13u) << type;
    }
}

TEST_P(DnsStaples, WriteQuestionToBufferMatchesWindows) {
    const GuestAddr buf = DATA + 0x1000, size = DATA + 0x80, name = DATA + 0x200;
    const auto write = [&](const std::u16string& n, u16 type, u16 xid, u32 rd, u32 in) {
        wstr(name, n);
        (void)memory.write_u32(size, in);
        std::vector<u8> fill(128, 0xCC);
        (void)memory.write_bytes(buf, fill.data(), fill.size());
        return static_cast<u32>(call(exports, "DnsWriteQuestionToBuffer_W", {buf, size, name, type, xid, rd}));
    };
    const auto bytes = [&](u32 n) {
        std::vector<u8> v(n);
        (void)memory.read_bytes(buf, v.data(), n);
        return v;
    };
    // Below 1472 bytes: FALSE, 1472 stored, nothing written.
    EXPECT_EQ(write(u"www.example.com", 1, 0x4321, 1, 1471), 0u);
    EXPECT_EQ(memory.read_u32(size).value_or(0), 1472u);
    EXPECT_EQ(memory.read_u8(buf).value_or(0), 0xCCu);
    // Probe wq www.example.com A xid 0x4321 rd=1, in=1472.
    ASSERT_EQ(write(u"www.example.com", 1, 0x4321, 1, 1472), 1u);
    EXPECT_EQ(memory.read_u32(size).value_or(0), 33u);
    EXPECT_EQ(bytes(33), (std::vector<u8>{0x43, 0x21, 0x01, 0x00, 0x00, 0x01, 0, 0, 0, 0, 0, 0,
                                         3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e',
                                         3, 'c', 'o', 'm', 0, 0x00, 0x01, 0x00, 0x01}));
    // rd FALSE, trailing dot, case kept, non-ASCII as UTF-8.
    ASSERT_EQ(write(u"www.example.com.", 28, 0xBEEF, 0, 4096), 1u);
    EXPECT_EQ(bytes(4)[2], 0x00u);
    EXPECT_EQ(memory.read_u32(size).value_or(0), 33u);
    ASSERT_EQ(write(u"bücher.example", 1, 8, 1, 4096), 1u);
    EXPECT_EQ(bytes(16)[12], 7u);
    EXPECT_EQ(bytes(16)[14], 0xC3u);
    // Root and empty name (empty: ERROR_INVALID_PARAMETER left behind).
    set_last_error(0xDEAD);
    ASSERT_EQ(write(u"", 1, 5, 1, 4096), 1u);
    EXPECT_EQ(memory.read_u32(size).value_or(0), 17u);
    EXPECT_EQ(get_last_error(), 87u);
    // An empty label: FALSE, size untouched, the labels before it written.
    EXPECT_EQ(write(u"a..b", 1, 6, 1, 4096), 0u);
    EXPECT_EQ(memory.read_u32(size).value_or(0), 4096u);
    EXPECT_EQ(bytes(15), (std::vector<u8>{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 'a', 0xCC}));
    // A 64-byte label fails; its bytes are there, its length byte is not.
    std::u16string label64(64, u'0');
    EXPECT_EQ(write(label64 + u".x", 1, 7, 1, 4096), 0u);
    EXPECT_EQ(bytes(14)[12], 0xCCu);
    EXPECT_EQ(bytes(14)[13], '0');
    std::u16string label63(63, u'0');
    EXPECT_EQ(write(label63 + u".x", 1, 7, 1, 4096), 1u);
    EXPECT_EQ(memory.read_u32(size).value_or(0), 83u);
}

TEST_P(DnsStaples, QueryArgumentsAndLocalNames) {
    const GuestAddr name = DATA + 0x200, out = DATA + 0x100;
    EXPECT_EQ(call(exports, "DnsQuery_A", {0, 1, 0, 0, out, 0}), 87u);
    const std::string lh = "localhost";
    (void)memory.write_bytes(name, reinterpret_cast<const u8*>(lh.c_str()), lh.size() + 1);
    ASSERT_EQ(call(exports, "DnsQuery_A", {name, 1, 0, 0, out, 0}), 0u);
    GuestAddr head = ptr(out);
    ASSERT_NE(head, 0u);
    EXPECT_EQ(memory.read_u16(head + 2 * P()).value_or(0), 1u);
    EXPECT_EQ(memory.read_u32(head + 2 * P() + 4).value_or(0), 0x2018u);   // probe qa localhost
    EXPECT_EQ(memory.read_u32(head + 2 * P() + 16).value_or(0), 0x0100007Fu);
    (void)call(exports, "DnsRecordListFree", {head, 1});
    // NULL ppQueryResults is accepted; a pReserved receives NULL.
    EXPECT_EQ(call(exports, "DnsQuery_A", {name, 1, 0, 0, 0, 0}), 0u);
    (void)memory.write_u64(DATA + 0x300, 1);
    ASSERT_EQ(call(exports, "DnsQuery_A", {name, 28, 0, 0, out, DATA + 0x300}), 0u);
    EXPECT_EQ(ptr(DATA + 0x300), 0u);
    head = ptr(out);
    std::vector<u8> six(16);
    (void)memory.read_bytes(head + 2 * P() + 16, six.data(), 16);
    EXPECT_EQ(six[15], 1u);
    // IP literal: answered as itself, last error untouched.
    const std::string lit = "1.2.3.4";
    (void)memory.write_bytes(name, reinterpret_cast<const u8*>(lit.c_str()), lit.size() + 1);
    set_last_error(0xDEAD);
    ASSERT_EQ(call(exports, "DnsQuery_A", {name, 1, 0, 0, out, 0}), 0u);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    EXPECT_EQ(memory.read_u32(ptr(out) + 2 * P() + 16).value_or(0), 0x04030201u);
    // An invalid name: ERROR_INVALID_NAME.
    const std::string bad = "a..b";
    (void)memory.write_bytes(name, reinterpret_cast<const u8*>(bad.c_str()), bad.size() + 1);
    EXPECT_EQ(call(exports, "DnsQuery_A", {name, 1, 0, 0, out, 0}), 123u);
}

TEST_P(DnsStaples, QueryExArgumentChecks) {
    const GuestAddr req = DATA + 0x400, res = DATA + 0x500, name = DATA + 0x600;
    wstr(name, u"localhost");
    const auto setup = [&](u32 reqver, u32 resver, GuestAddr qname) {
        std::vector<u8> zero(0x100, 0);
        (void)memory.write_bytes(req, zero.data(), zero.size());
        (void)memory.write_bytes(res, zero.data(), zero.size());
        (void)memory.write_u32(req, reqver);
        if (x64()) (void)memory.write_u64(req + 8, qname); else (void)memory.write_u32(req + 4, static_cast<u32>(qname));
        (void)memory.write_u16(req + 2 * P(), 1);
        (void)memory.write_u32(res, resver);
    };
    EXPECT_EQ(call(exports, "DnsQueryEx", {0, res, 0}), 87u);
    setup(1, 1, name);
    EXPECT_EQ(call(exports, "DnsQueryEx", {req, 0, 0}), 87u);
    setup(0, 1, name);
    EXPECT_EQ(call(exports, "DnsQueryEx", {req, res, 0}), 87u);
    setup(1, 2, name);
    EXPECT_EQ(call(exports, "DnsQueryEx", {req, res, 0}), 87u);
    setup(1, 1, 0);
    EXPECT_EQ(call(exports, "DnsQueryEx", {req, res, 0}), 87u);
    setup(1, 1, name);
    ASSERT_EQ(call(exports, "DnsQueryEx", {req, res, 0}), 0u);
    EXPECT_EQ(memory.read_u32(res + 4).value_or(1), 0u);
    const GuestAddr records = x64() ? memory.read_u64(res + 16).value_or(0) : memory.read_u32(res + 16).value_or(0);
    ASSERT_NE(records, 0u);
    EXPECT_EQ(memory.read_u32(records + 2 * P() + 4).value_or(0), 0x2008u);   // probe qex localhost
    // A zeroed cancel handle: ERROR_INVALID_PARAMETER.
    std::vector<u8> zero(32, 0);
    (void)memory.write_bytes(DATA + 0x700, zero.data(), zero.size());
    EXPECT_EQ(call(exports, "DnsCancelQuery", {DATA + 0x700}), 87u);
}

INSTANTIATE_TEST_SUITE_P(Bitness, DnsStaples, ::testing::Values(false, true));

// -----------------------------------------------------------------------------
// iphlpapi
// -----------------------------------------------------------------------------

/// The udpmib.h / netioapi.h layouts the probe measured.
TEST(IphlpapiUdpLayout, ProbeLayoutLines) {
    for (const char* file : {"net_staples_probe32.expected", "net_staples_probe64.expected"}) {
        std::ifstream in(std::string(VITREO_SOURCE_DIR) + "/tests/oracle_data/" + file);
        ASSERT_TRUE(in) << file;
        std::map<std::string, int> v;
        std::string line;
        while (std::getline(in, line)) {
            std::istringstream s(line);
            std::string kind, rest;
            s >> kind >> rest;
            if ((kind == "sizeof" || kind == "off") && rest.find('=') != std::string::npos) {
                v[kind + " " + rest.substr(0, rest.find('='))] = std::stoi(rest.substr(rest.find('=') + 1));
            }
        }
        EXPECT_EQ(v["sizeof MIB_UDPROW"], 8);
        EXPECT_EQ(v["sizeof MIB_UDPROW_OWNER_PID"], 12);
        EXPECT_EQ(v["sizeof MIB_UDP6ROW"], 24);
        EXPECT_EQ(v["sizeof MIB_UDP6ROW_OWNER_PID"], 28);
        EXPECT_EQ(v["off MIB_UDPTABLE.table"], 4);
        EXPECT_EQ(v["off MIB_UDP6ROW_OWNER_PID.dwLocalScopeId"], 16);
        EXPECT_EQ(v["off MIB_UDP6ROW_OWNER_PID.dwLocalPort"], 20);
        EXPECT_EQ(v["off MIB_UDP6ROW_OWNER_PID.dwOwningPid"], 24);
        EXPECT_EQ(v["sizeof MIB_IPINTERFACE_ROW"], 168);
        EXPECT_EQ(v["off MIB_IPINTERFACE_TABLE.Table"], 8);
        EXPECT_EQ(v["off MIB_IPINTERFACE_ROW.ZoneIndices"], 80);
        EXPECT_EQ(v["off MIB_IPINTERFACE_ROW.Metric"], 148);
        EXPECT_EQ(v["off MIB_IPINTERFACE_ROW.Connected"], 156);
        EXPECT_EQ(v["off MIB_IPINTERFACE_ROW.TransmitOffload"], 164);
        EXPECT_EQ(v["sizeof MIB_UNICASTIPADDRESS_ROW"], 80);
        EXPECT_EQ(v["off MIB_UNICASTIPADDRESS_ROW.InterfaceLuid"], 32);
        EXPECT_EQ(v["off MIB_UNICASTIPADDRESS_ROW.InterfaceIndex"], 40);
    }
}

class IphlpStaples : public NetFixture {
protected:
    void SetUp() override {
        NetFixture::SetUp();
        exports = create_iphlpapi_thunks(ip);
    }
    IphlpapiManager ip;
    DllExports exports;
};

TEST_P(IphlpStaples, ExtendedUdpTableArguments) {
    const GuestAddr size = DATA + 0x80, table = DATA + 0x1000;
    (void)memory.write_u32(size, 0);
    EXPECT_EQ(call(exports, "GetExtendedUdpTable", {0, 0, 0, 2, 0, 0}), 87u);
    for (u32 af : {0u, 99u}) EXPECT_EQ(call(exports, "GetExtendedUdpTable", {0, size, 0, af, 0, 0}), 87u);
    EXPECT_EQ(call(exports, "GetExtendedUdpTable", {0, size, 0, 2, 3, 0}), 87u);
    EXPECT_EQ(memory.read_u32(size).value_or(1), 0u);   // untouched
    // Size query: ERROR_INSUFFICIENT_BUFFER with header + rows.
    for (u32 af : {2u, 23u}) {
        for (u32 cls : {0u, 1u}) {
            (void)memory.write_u32(size, 0);
            ASSERT_EQ(call(exports, "GetExtendedUdpTable", {0, size, 1, af, cls, 1}), 122u);
            const u32 need = memory.read_u32(size).value_or(0);
            const u32 row = af == 2 ? (cls ? 12u : 8u) : (cls ? 28u : 24u);
            EXPECT_EQ((need - 4) % row, 0u);
            if (need <= 0xF000) {
                (void)memory.write_u32(size, 0xF000);
                EXPECT_EQ(call(exports, "GetExtendedUdpTable", {table, size, 1, af, cls, 0}), 0u);
            }
        }
    }
}

TEST_P(IphlpStaples, BestInterfaceEx) {
    const GuestAddr sa = DATA + 0x100, out = DATA + 0x80;
    std::vector<u8> zero(28, 0);
    const auto set_v4 = [&](const char* text) {
        (void)memory.write_bytes(sa, zero.data(), zero.size());
        (void)memory.write_u16(sa, 2);
        u32 a = 0;
        inet_pton(AF_INET, text, &a);
        (void)memory.write_u32(sa + 4, a);
    };
    (void)memory.write_u32(out, 0xDEAD);
    EXPECT_EQ(call(exports, "GetBestInterfaceEx", {0, out}), 87u);
    set_v4("127.0.0.1");
    EXPECT_EQ(call(exports, "GetBestInterfaceEx", {sa, 0}), 87u);
    (void)memory.write_u16(sa, 99);
    EXPECT_EQ(call(exports, "GetBestInterfaceEx", {sa, out}), 87u);
    (void)memory.write_u16(sa, 0);
    EXPECT_EQ(call(exports, "GetBestInterfaceEx", {sa, out}), 87u);
    EXPECT_EQ(memory.read_u32(out).value_or(0), 0xDEADu);
    set_v4("127.0.0.1");
    ASSERT_EQ(call(exports, "GetBestInterfaceEx", {sa, out}), 0u);
    EXPECT_NE(memory.read_u32(out).value_or(0), 0u);
    set_v4("224.0.0.1");
    ASSERT_EQ(call(exports, "GetBestInterfaceEx", {sa, out}), 0u);
    EXPECT_EQ(memory.read_u32(out).value_or(1), 0u);
    // IPv6 :: is ERROR_NOT_FOUND with the index untouched.
    (void)memory.write_bytes(sa, zero.data(), zero.size());
    (void)memory.write_u16(sa, 23);
    (void)memory.write_u32(out, 0xDEAD);
    EXPECT_EQ(call(exports, "GetBestInterfaceEx", {sa, out}), 1168u);
    EXPECT_EQ(memory.read_u32(out).value_or(0), 0xDEADu);
    (void)memory.write_u8(sa + 8, 0xFF);
    (void)memory.write_u8(sa + 9, 0x02);
    (void)memory.write_u8(sa + 23, 0x01);
    EXPECT_EQ(call(exports, "GetBestInterfaceEx", {sa, out}), 0u);
    EXPECT_EQ(memory.read_u32(out).value_or(1), 0u);
}

TEST_P(IphlpStaples, IpInterfaceTableArguments) {
    const GuestAddr out = DATA + 0x80;
    (void)memory.write_u64(out, 1);
    set_last_error(0xDEAD);
    EXPECT_EQ(call(exports, "GetIpInterfaceTable", {99, out}), 87u);
    EXPECT_EQ(get_last_error(), 0u);
    EXPECT_EQ(ptr(out), 1u);
    EXPECT_EQ(call(exports, "GetIpInterfaceTable", {2, 0}), 87u);
}

TEST_P(IphlpStaples, NotifyUnicastIpAddressChangeBadFamily) {
    const GuestAddr out = DATA + 0x80;
    (void)memory.write_u64(out, 0x1111);
    if (!x64()) (void)memory.write_u32(out, 0x1111);
    EXPECT_EQ(call(exports, "NotifyUnicastIpAddressChange", {99, 0x5000, 0x55, 1, out}), 87u);
    EXPECT_EQ(ptr(out), 0u);   // probe nuac af=99: handle=null
}

INSTANTIATE_TEST_SUITE_P(Bitness, IphlpStaples, ::testing::Values(false, true));

// -----------------------------------------------------------------------------
// wininet / winhttp
// -----------------------------------------------------------------------------

class InetStaples : public NetFixture {
protected:
    void SetUp() override {
        NetFixture::SetUp();
        inet_exports = create_wininet_thunks(inet);
        http_exports = create_winhttp_thunks(http);
    }
    WinInetManager inet;
    WinHttpManager http;
    DllExports inet_exports;
    DllExports http_exports;
};

TEST_P(InetStaples, ConnectedStateExW) {
    const GuestAddr flags = DATA + 0x80, name = DATA + 0x100;
    // dwReserved != 0: FALSE, ERROR_INVALID_PARAMETER, *lpdwFlags = 0.
    (void)memory.write_u32(flags, 0xDEAD);
    set_last_error(0xDEAD);
    EXPECT_EQ(call(inet_exports, "InternetGetConnectedStateExW", {flags, name, 300, 1}), 0u);
    EXPECT_EQ(get_last_error(), 87u);
    EXPECT_EQ(memory.read_u32(flags).value_or(1), 0u);
    // Truncation: 3 characters hold two and the terminator.
    std::vector<u8> fill(64, 0xCC);
    (void)memory.write_bytes(name, fill.data(), fill.size());
    const u64 connected = call(inet_exports, "InternetGetConnectedStateExW", {flags, name, 3, 0});
    const u32 f = memory.read_u32(flags).value_or(0);
    EXPECT_EQ(f & 0x10u, 0x10u);   // INTERNET_RAS_INSTALLED
    if (connected) {
        EXPECT_EQ(f & 0x02u, 0x02u);
        EXPECT_EQ(memory.read_u16(name).value_or(0), u'L');
        EXPECT_EQ(memory.read_u16(name + 2).value_or(0), u'A');
        EXPECT_EQ(memory.read_u16(name + 4).value_or(1), 0u);
        EXPECT_EQ(memory.read_u16(name + 6).value_or(0), 0xCCCCu);
        ASSERT_EQ(call(inet_exports, "InternetGetConnectedStateExW", {flags, name, 300, 0}), 1u);
        EXPECT_EQ(rwstr(name), u"LAN Connection");
    }
    // cchNameLen 0 still terminates the first character; NULL pointers skip.
    (void)memory.write_bytes(name, fill.data(), fill.size());
    (void)call(inet_exports, "InternetGetConnectedStateExW", {flags, name, 0, 0});
    EXPECT_EQ(memory.read_u16(name).value_or(1), 0u);
    EXPECT_EQ(call(inet_exports, "InternetGetConnectedStateExW", {0, 0, 300, 0}), connected);
}

TEST_P(InetStaples, WebSocketCloseHandleChecks) {
    EXPECT_EQ(call(http_exports, "WinHttpWebSocketClose", {0, 1000, 0, 0}), 6u);
    const GuestAddr agent = DATA + 0x100;
    wstr(agent, u"probe");
    const u64 session = call(http_exports, "WinHttpOpen", {agent, 1, 0, 0, 0});
    ASSERT_NE(session, 0u);
    EXPECT_EQ(call(http_exports, "WinHttpWebSocketClose", {session, 1000, 0, 0}), 12018u);
    (void)call(http_exports, "WinHttpCloseHandle", {session});
}

INSTANTIATE_TEST_SUITE_P(Bitness, InetStaples, ::testing::Values(false, true));

}  // namespace
