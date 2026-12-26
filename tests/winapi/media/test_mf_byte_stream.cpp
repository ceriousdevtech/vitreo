// IMFByteStream over files, temp files, guest IStreams and wrappers; IStream
// over an IMFByteStream; asynchronous I/O and file creation. The probe's
// procedures (tools/oracle_probe/mf_platform_probe.c probe_file_streams /
// probe_temp / probe_istream / probe_async and mf_m1_addenda_probe.c
// probe_bs_length) run on Vitreo's objects and every row is compared with
// mf_platform_probe{64,32}.expected and mf_m1_addenda_probe{64,32}.expected.
//
// The file system under the streams is a test double of the CreateFileW
// family (MfFileIo) over a host temporary directory: dispositions, share
// modes, access checks and delete-on-close as CreateFileW defines them.
#include "mf_platform_fixture.hpp"
#include "mf_oracle_replay.hpp"
#include "host_mf_file_io.hpp"

#include <cstdarg>
#include <filesystem>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vitreo/com_iids.hpp>
#include <winapi/media/media_iids.hpp>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

std::string fmt(const char* f, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

constexpr u32 W32(u32 e) { return 0x80070000u | e; }


constexpr MfGuid MF_BYTESTREAM_ORIGIN_NAME = mf_guid(0xfc358288, 0x3cb6, 0x460c, 0xa4, 0x24, 0xb6, 0x68, 0x12, 0x60, 0x37, 0x5a);
constexpr MfGuid MF_BYTESTREAM_LAST_MODIFIED_TIME = mf_guid(0xfc35828b, 0x3cb6, 0x460c, 0xa4, 0x24, 0xb6, 0x68, 0x12, 0x60, 0x37, 0x5a);
constexpr MfGuid IID_IStream = kIID_IStream;
constexpr MfGuid IID_ISequentialStream = mf_guid(0x0c733a30, 0x2a1c, 0x11ce, 0xad, 0xe5, 0x00, 0xaa, 0x00, 0x44, 0x77, 0x3d);
constexpr MfGuid IID_IMFGetService = kIID_IMFGetService;
constexpr MfGuid IID_IMFByteStreamBuffering = mf_guid(0x6d66d782, 0x1d4f, 0x4db7, 0x8c, 0x63, 0xcb, 0x8c, 0x77, 0xf1, 0xef, 0x5e);
constexpr MfGuid IID_IMFByteStreamCacheControl = mf_guid(0xf5042ea4, 0x7a96, 0x4a75, 0xaa, 0x7b, 0x2b, 0xe1, 0xef, 0x7f, 0x88, 0xd5);
constexpr MfGuid IID_IMFByteStreamTimeSeek = mf_guid(0x64976bfa, 0xfb61, 0x4041, 0x90, 0x69, 0x8c, 0x9a, 0x5f, 0x65, 0x9b, 0xeb);
constexpr MfGuid IID_IPropertyStore = kIID_IPropertyStore;

enum : u32 { GetCapabilities = 3, GetLength, SetLength, GetCurrentPosition, SetCurrentPosition, IsEndOfStream, Read,
             BeginRead, EndRead, Write, BeginWrite, EndWrite, Seek, Flush, Close };

std::string guid_text(const MfGuid& g) {
    if (g == IID_IMFGetService) return "IID_IMFGetService";
    if (g == MfObjectTable::iid(MfIface::Attributes)) return "IID_IMFAttributes";
    if (g == MfObjectTable::iid(MfIface::ByteStream)) return "IID_IMFByteStream";
    if (g == IID_IPropertyStore) return "IID_IPropertyStore";
    return fmt("{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", g.data1, g.data2, g.data3, g.data4[0], g.data4[1],
               g.data4[2], g.data4[3], g.data4[4], g.data4[5], g.data4[6], g.data4[7]);
}

std::string caps_text(u32 c) {
    static const std::pair<u32, const char*> k[] = {{1, "IS_READABLE"}, {2, "IS_WRITABLE"}, {4, "IS_SEEKABLE"},
                                                    {8, "IS_REMOTE"}, {0x80, "IS_DIRECTORY"}, {0x100, "HAS_SLOW_SEEK"},
                                                    {0x200, "IS_PARTIALLY_DOWNLOADED"}, {0x400, "SHARE_WRITE"},
                                                    {0x800, "DOES_NOT_USE_NETWORK"}};
    std::string s;
    for (const auto& [v, n] : k)
        if (c & v) s += (s.empty() ? "" : "|") + std::string(n);
    return s.empty() ? "0" : s;
}

class MfByteStreamTest : public MfPlatformFixture {
protected:
    void SetUp() override {
        MfPlatformFixture::SetUp();
        char tmpl[] = "/tmp/vitreo_mfbs_XXXXXX";
        ASSERT_NE(::mkdtemp(tmpl), nullptr);
        root = tmpl;
        ::mkdir((root + "/tmp").c_str(), 0755);
        io = std::make_shared<HostMfFileIo>(root);
        mgr.services().files = io;
    }
    void TearDown() override {
        MfPlatformFixture::TearDown();
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    std::vector<std::string> out;
    void put(std::string s) { out.push_back(std::move(s)); }
    void row(const std::string& n, u32 h) { put(fmt("%s -> %08x", n.c_str(), h)); }
    void rowv(const std::string& n, u32 h, u64 v) {
        if (v == 0xCCCCCCCCull || v == 0xCCCCCCCCCCCCCCCCull) put(fmt("%s -> %08x unchanged", n.c_str(), h));
        else put(fmt("%s -> %08x %llu", n.c_str(), h, static_cast<unsigned long long>(v)));
    }
    void compare(const Recording& r, const std::string& section, const std::function<bool(const std::string&)>& skip = {}) {
        std::vector<std::string> want;
        for (const auto& l : r.section(section)) if (!skip || !skip(l)) want.push_back(l);
        for (usize i = 0; i < std::max(want.size(), out.size()); ++i) {
            const std::string w = i < want.size() ? want[i] : "<missing>";
            const std::string g = i < out.size() ? out[i] : "<missing>";
            EXPECT_EQ(g, w) << section << " line " << i;
            if (g != w) break;
        }
        EXPECT_EQ(out.size(), want.size()) << section;
        out.clear();
    }

    std::u16string path_known = u"C:\\mfm1_probe_known.bin";
    std::u16string path_missing = u"C:\\mfm1_probe_missing.bin";
    GuestAddr wstr(const std::u16string& s) {
        const GuestAddr p = alloc((s.size() + 1) * 2);
        for (usize i = 0; i <= s.size(); ++i) (void)memory.write_u16(p + i * 2, i < s.size() ? s[i] : 0);
        return p;
    }
    void make_known_file() {
        std::vector<u8> b(1000);
        for (u32 i = 0; i < 1000; ++i) b[i] = static_cast<u8>(i * 7 + 3);
        FILE* f = std::fopen(io->host(path_known).c_str(), "wb");
        ASSERT_NE(f, nullptr);
        std::fwrite(b.data(), 1, b.size(), f);
        std::fclose(f);
    }
    void delete_file(const std::u16string& p) { ::unlink(io->host(p).c_str()); }
    std::pair<u32, GuestAddr> create(u32 a, u32 o, u32 f, const std::u16string& p) {
        const GuestAddr po = out_ptr();
        const u32 h = mgr.byte_streams().create_file(marshaler, a, o, f, wstr(p), po);
        return {h, h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(po)) : 0};
    }
    u64 q(GuestAddr bs, u32 slot, u32* hr_out = nullptr, u64 preset = 7) {
        const GuestAddr p = alloc(8);
        (void)memory.write_u64(p, preset);
        const u32 h = hr(MfIface::ByteStream, bs, slot, {p});
        if (hr_out) *hr_out = h;
        return slot == GetCapabilities || slot == IsEndOfStream ? rd32(p) : rd64(p);
    }
    std::vector<u64> a64(std::vector<u64> pre, u64 v) {
        push64(pre, v);
        return pre;
    }
    u32 set_pos(GuestAddr bs, u64 v) { return hr(MfIface::ByteStream, bs, SetCurrentPosition, a64({}, v)); }
    u32 set_len(GuestAddr bs, u64 v) { return hr(MfIface::ByteStream, bs, SetLength, a64({}, v)); }
    u32 seek(GuestAddr bs, u32 origin, i64 off, u32 flags, GuestAddr pcur) {
        std::vector<u64> a{origin};
        push64(a, static_cast<u64>(off));
        a.push_back(flags);
        a.push_back(pcur);
        return hr(MfIface::ByteStream, bs, Seek, a);
    }
    std::pair<u32, u32> rw(GuestAddr bs, u32 slot, GuestAddr buf, u32 n, u32 preset = 0xCCCCCCCCu) {
        const GuestAddr p = alloc(4);
        (void)memory.write_u32(p, preset);
        const u32 h = hr(MfIface::ByteStream, bs, slot, {buf, n, p});
        return {h, rd32(p)};
    }
    void bs_facts(const std::string& name, u32 h, GuestAddr bs) {
        if (h != S_OK_HR || bs == 0) { row(name, h); return; }
        const u32 caps = static_cast<u32>(q(bs, GetCapabilities, nullptr, 0));
        const u64 len = q(bs, GetLength, nullptr, 0);
        const u64 pos = q(bs, GetCurrentPosition, nullptr, 7);
        put(fmt("%s -> %08x caps=", name.c_str(), h) + caps_text(caps) +
            fmt(" length=%llu pos=%llu", static_cast<unsigned long long>(len), static_cast<unsigned long long>(pos)));
    }
    void qi_row(const std::string& prefix, MfIface i, GuestAddr cell, const MfGuid& iid) {
        auto [h, p] = qi(i, cell, iid);
        row(prefix + " QI " + guid_text(iid), h);
        if (h == S_OK_HR && p) (void)mgr.table().release(marshaler, p);
    }
    u32 refcount(GuestAddr cell) {
        const u32 n = mgr.table().add_ref(cell);
        (void)mgr.table().release(marshaler, cell);
        return n - 1;
    }

    std::string root;
    std::shared_ptr<HostMfFileIo> io;
    std::mutex end_mutex;
    std::vector<std::pair<GuestAddr, bool>> end_calls;  // results the callback was invoked with
};

TEST_P(MfByteStreamTest, FileStreamsMatchRecording) {
    const Recording r = Recording::load("mf_platform_probe", is64 ? 64 : 32);
    const std::pair<u32, const char*> access[] = {{1, "READ"}, {2, "WRITE"}, {3, "READWRITE"}};
    const std::pair<u32, const char*> opens[] = {{0, "FAIL_IF_NOT_EXIST"}, {1, "FAIL_IF_EXIST"}, {2, "RESET_IF_EXIST"},
                                                 {3, "APPEND_IF_EXIST"}, {4, "DELETE_IF_EXIST"}};
    const std::pair<u32, const char*> flags[] = {{0, "NONE"}, {2, "ALLOW_WRITE_SHARING"}};
    for (int ex = 1; ex >= 0; --ex)
        for (const auto& [a, an] : access)
            for (const auto& [o, on] : opens)
                for (const auto& [f, fname] : flags) {
                    if (ex) make_known_file(); else delete_file(path_missing);
                    auto [h, bs] = create(a, o, f, ex ? path_known : path_missing);
                    bs_facts(fmt("MFCreateFile(%s, %s, %s, %s)", an, on, fname, ex ? "existing" : "missing"), h, bs);
                    if (bs) EXPECT_EQ(release(MfIface::ByteStream, bs), 0u);
                    if (!ex) put(fmt("missing file exists after: %d", io->exists(path_missing) ? 1 : 0));
                    delete_file(path_missing);
                }
    make_known_file();
    {
        const GuestAddr po = out_ptr();
        row("MFCreateFile(NULL url)", mgr.byte_streams().create_file(marshaler, 1, 0, 0, 0, po));
        row("MFCreateFile(NULL out)", mgr.byte_streams().create_file(marshaler, 1, 0, 0, wstr(path_known), 0));
        auto [h, bs] = create(1, 0, 0, u"file:///" + path_known);
        bs_facts("MFCreateFile(file:/// url)", h, bs);
        if (bs) (void)release(MfIface::ByteStream, bs);
    }
    auto [hc, bs] = create(1, 0, 0, path_known);
    ASSERT_EQ(hc, S_OK_HR);
    const GuestAddr buf = alloc(600);
    u32 h = 0;
    {
        auto [h0, g0] = rw(bs, Read, buf, 0);
        rowv("Read 0", h0, g0);
        auto [h1, g1] = rw(bs, Read, buf, 500);
        put(fmt("Read 500 -> %08x got=%u first=%u last=%u", h1, g1, memory.read_u8(buf).value(), memory.read_u8(buf + 499).value()));
        const u64 p1 = q(bs, GetCurrentPosition, &h, 0);
        rowv("GetCurrentPosition after 500", h, p1);
        const u64 e1 = q(bs, IsEndOfStream, &h, 7);
        rowv("IsEndOfStream at 500", h, e1);
        row("SetCurrentPosition(900)", set_pos(bs, 900));
        auto [h2, g2] = rw(bs, Read, buf, 500);
        rowv("Read 500 at 900 (past end)", h2, g2);
        const u64 e2 = q(bs, IsEndOfStream, &h, 7);
        rowv("IsEndOfStream at 1000", h, e2);
        auto [h3, g3] = rw(bs, Read, buf, 10);
        rowv("Read at end", h3, g3);
        row("SetCurrentPosition(2000) past end", set_pos(bs, 2000));
        const u64 p2 = q(bs, GetCurrentPosition, &h, 0);
        rowv("GetCurrentPosition after 2000", h, p2);
        const u64 e3 = q(bs, IsEndOfStream, &h, 7);
        rowv("IsEndOfStream at 2000", h, e3);
        auto [h4, g4] = rw(bs, Read, buf, 10);
        rowv("Read at 2000", h4, g4);
        const GuestAddr pp = alloc(8);
        (void)memory.write_u64(pp, 0);
        rowv("Seek(msoBegin, 10)", seek(bs, 0, 10, 0, pp), rd64(pp));
        (void)memory.write_u64(pp, 0);
        rowv("Seek(msoCurrent, -5)", seek(bs, 1, -5, 0, pp), rd64(pp));
        (void)memory.write_u64(pp, 7);
        rowv("Seek(msoCurrent, -100) before start", seek(bs, 1, -100, 0, pp), rd64(pp));
        rowv("GetCurrentPosition after negative seek", S_OK_HR, q(bs, GetCurrentPosition, nullptr, 0));
        (void)memory.write_u64(pp, 0);
        rowv("Seek(msoBegin, 20, CANCEL_PENDING_IO)", seek(bs, 0, 20, 1, pp), rd64(pp));
        row("Seek(msoBegin, 30, NULL out)", seek(bs, 0, 30, 0, 0));
        (void)memory.write_u64(pp, 0);
        rowv("Seek((MFBYTESTREAM_SEEK_ORIGIN)2, 0)", seek(bs, 2, 0, 0, pp), rd64(pp));
        (void)memory.write_u64(pp, 0);
        rowv("Seek(msoBegin, 5000) past end", seek(bs, 0, 5000, 0, pp), rd64(pp));
        auto [h5, g5] = rw(bs, Write, buf, 10);
        rowv("Write on read stream", h5, g5);
        row("SetLength on read stream", set_len(bs, 10));
        row("Flush on read stream", hr(MfIface::ByteStream, bs, Flush));
        row("Read(NULL count)", hr(MfIface::ByteStream, bs, Read, {buf, 1, 0}));
    }
    {
        auto [qh, at] = qi(MfIface::ByteStream, bs, MfObjectTable::iid(MfIface::Attributes));
        row("QI IMFAttributes", qh);
        auto o = mgr.table().find_as<MfByteStreamObject>(bs);
        const auto items = o->attrs.items();
        rowv("  attributes count", S_OK_HR, items.size());
        for (const auto& it : items) {
            put(std::string("file stream attribute ") +
                (it.key == MF_BYTESTREAM_ORIGIN_NAME ? "MF_BYTESTREAM_ORIGIN_NAME"
                 : it.key == MF_BYTESTREAM_LAST_MODIFIED_TIME ? "MF_BYTESTREAM_LAST_MODIFIED_TIME" : "?") +
                fmt(": type=%u", it.vt));
        }
        (void)mgr.table().release(marshaler, at);
    }
    for (const MfGuid& iid : {IID_IMFGetService, IID_IStream, IID_IMFByteStreamBuffering, IID_IMFByteStreamCacheControl,
                              IID_IMFByteStreamTimeSeek, IID_IPropertyStore}) {
        qi_row("file stream", MfIface::ByteStream, bs, iid);
    }
    {
        auto [h1, b1] = create(1, 0, 0, path_known);
        row("second MFCreateFile(READ) while read-open", h1);
        if (b1) (void)release(MfIface::ByteStream, b1);
        auto [h2, b2] = create(2, 0, 0, path_known);
        row("second MFCreateFile(WRITE) while read-open", h2);
        if (b2) (void)release(MfIface::ByteStream, b2);
        auto [h3, b3] = create(2, 0, 2, path_known);
        row("second MFCreateFile(WRITE, ALLOW_WRITE_SHARING) while read-open", h3);
        if (b3) (void)release(MfIface::ByteStream, b3);
    }
    row("Close", hr(MfIface::ByteStream, bs, Close));
    row("Close twice", hr(MfIface::ByteStream, bs, Close));
    {
        u32 hh = 0;
        const GuestAddr pc = alloc(4);
        (void)memory.write_u32(pc, 0xCCCCCCCCu);
        hh = hr(MfIface::ByteStream, bs, GetCapabilities, {pc});
        rowv("after Close GetCapabilities", hh, rd32(pc));
        const GuestAddr pq = alloc(8);
        (void)memory.write_u64(pq, 7);
        hh = hr(MfIface::ByteStream, bs, GetLength, {pq});
        rowv("after Close GetLength", hh, rd64(pq));
        hh = hr(MfIface::ByteStream, bs, GetCurrentPosition, {pq});
        rowv("after Close GetCurrentPosition", hh, rd64(pq));
        row("after Close SetCurrentPosition", set_pos(bs, 0));
        const GuestAddr pe = alloc(4);
        (void)memory.write_u32(pe, 7);
        hh = hr(MfIface::ByteStream, bs, IsEndOfStream, {pe});
        rowv("after Close IsEndOfStream", hh, rd32(pe));
        auto [hr1, g1] = rw(bs, Read, buf, 10);
        rowv("after Close Read", hr1, g1);
        auto [hw1, g2] = rw(bs, Write, buf, 10, g1);
        rowv("after Close Write", hw1, g2);
        rowv("after Close Seek", seek(bs, 0, 0, 0, pq), rd64(pq));
        row("after Close SetLength", set_len(bs, 0));
        row("after Close Flush", hr(MfIface::ByteStream, bs, Flush));
        const GuestAddr cb = make_fake({kIID_IMFAsyncCallback});
        row("after Close BeginRead", hr(MfIface::ByteStream, bs, BeginRead, {buf, 10, cb, 0}));
    }
    {
        auto [h2, b2] = create(2, 0, 0, path_known);
        row("MFCreateFile(WRITE) after Close of the reader", h2);
        if (b2) (void)release(MfIface::ByteStream, b2);
    }
    EXPECT_EQ(release(MfIface::ByteStream, bs), 0u);
    make_known_file();
    auto [hw, ws] = create(3, 0, 0, path_known);
    ASSERT_EQ(hw, S_OK_HR);
    {
        const GuestAddr b = alloc(64);
        fill(b, 64, 0x42);
        (void)set_pos(ws, 990);
        auto [h1, n1] = rw(ws, Write, b, 64);
        rowv("Write 64 at 990", h1, n1);
        put(fmt("after write: length=%llu pos=%llu", static_cast<unsigned long long>(q(ws, GetLength, nullptr, 0)),
                static_cast<unsigned long long>(q(ws, GetCurrentPosition, nullptr, 0))));
        row("SetLength(4000) grow", set_len(ws, 4000));
        put(fmt("after grow: length=%llu pos=%llu", static_cast<unsigned long long>(q(ws, GetLength, nullptr, 0)),
                static_cast<unsigned long long>(q(ws, GetCurrentPosition, nullptr, 0))));
        row("SetLength(100) shrink", set_len(ws, 100));
        put(fmt("after shrink: length=%llu pos=%llu", static_cast<unsigned long long>(q(ws, GetLength, nullptr, 0)),
                static_cast<unsigned long long>(q(ws, GetCurrentPosition, nullptr, 0))));
        row("SetLength(4 GiB)", set_len(ws, 0x100000000ull));
        put(fmt("after 4 GiB SetLength: length=%llu", static_cast<unsigned long long>(q(ws, GetLength, nullptr, 0))));
        (void)set_len(ws, 100);
        row("Flush", hr(MfIface::ByteStream, ws, Flush));
        (void)set_pos(ws, 50);
        const GuestAddr rb = alloc(8);
        auto [h2, g2] = rw(ws, Read, rb, 8, 0);
        (void)h2;
        put(fmt("read back at 50 on readwrite: got=%u first=%u", g2, memory.read_u8(rb).value()));
        (void)hr(MfIface::ByteStream, ws, Close);
        (void)release(MfIface::ByteStream, ws);
        put(fmt("file exists after close: %u", io->exists(path_known) ? 1u : 0u));
    }
    compare(r, "IMFByteStream file");
    EXPECT_EQ(io->open_count(), 0u);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfByteStreamTest, TempFilesMatchRecording) {
    const Recording r = Recording::load("mf_platform_probe", is64 ? 64 : 32);
    const std::pair<u32, const char*> access[] = {{1, "MF_ACCESSMODE_READ"}, {2, "MF_ACCESSMODE_WRITE"}, {3, "MF_ACCESSMODE_READWRITE"}};
    const std::pair<u32, const char*> opens[] = {{0, "MF_OPENMODE_FAIL_IF_NOT_EXIST"}, {1, "MF_OPENMODE_FAIL_IF_EXIST"},
                                                 {2, "MF_OPENMODE_RESET_IF_EXIST"}, {3, "MF_OPENMODE_APPEND_IF_EXIST"},
                                                 {4, "MF_OPENMODE_DELETE_IF_EXIST"}};
    for (const auto& [a, an] : access)
        for (const auto& [o, on] : opens) {
            const GuestAddr po = out_ptr();
            const u32 h = mgr.byte_streams().create_temp_file(marshaler, a, o, 0, po);
            const GuestAddr bs = h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(po)) : 0;
            bs_facts(fmt("MFCreateTempFile(%s, %s)", an, on), h, bs);
            if (!bs) continue;
            auto o2 = mgr.table().find_as<MfByteStreamObject>(bs);
            const auto name = o2->attrs.get(MF_BYTESTREAM_ORIGIN_NAME);
            const bool had = name.has_value();
            const bool before = had && io->exists(name->str);
            if (a != 1) {
                const GuestAddr b = alloc(10);
                fill(b, 10, 0);
                (void)rw(bs, Write, b, 10);
            }
            EXPECT_EQ(release(MfIface::ByteStream, bs), 0u);
            const bool after = had && io->exists(name->str);
            put(fmt("temp file: origin_name=%d exists_while_open=%d exists_after_release=%d", had ? 1 : 0, before ? 1 : 0,
                    after ? 1 : 0));
        }
    compare(r, "IMFByteStream temp");
    EXPECT_EQ(io->open_count(), 0u);
}

TEST_P(MfByteStreamTest, LengthModelMatchesRecording) {
    // mf_m1_addenda_probe "Byte stream length".
    const Recording r = Recording::load("mf_m1_addenda_probe", is64 ? 64 : 32);
    const std::u16string p = u"C:\\tmp\\mfm1_addenda_len.bin";
    auto known = [&] {
        std::vector<u8> b(1000);
        for (u32 i = 0; i < 1000; ++i) b[i] = static_cast<u8>(i * 7 + 3);
        FILE* f = std::fopen(io->host(p).c_str(), "wb");
        std::fwrite(b.data(), 1, b.size(), f);
        std::fclose(f);
    };
    auto disk = [&] {
        struct stat st;
        return ::stat(io->host(p).c_str(), &st) == 0 ? static_cast<u64>(st.st_size) : ~u64{0};
    };
    auto state = [&](const std::string& n, GuestAddr bs) {
        u32 h1 = 0, h2 = 0, h3 = 0;
        const u64 len = q(bs, GetLength, &h1, 7), pos = q(bs, GetCurrentPosition, &h2, 7), e = q(bs, IsEndOfStream, &h3, 7);
        put(fmt("%s: length=%08x %llu pos=%08x %llu eos=%08x %d disk=%llu", n.c_str(), h1,
                static_cast<unsigned long long>(len), h2, static_cast<unsigned long long>(pos), h3, static_cast<int>(e),
                static_cast<unsigned long long>(disk())));
    };
    const GuestAddr b = alloc(64);
    fill(b, 64, 0x42);
    known();
    auto [h, bs] = create(3, 0, 0, p);
    state("a open", bs);
    row("a SetLength(500)", set_len(bs, 500));
    state("a after SetLength(500)", bs);
    row("a SetLength(1500)", set_len(bs, 1500));
    state("a after SetLength(1500)", bs);
    (void)set_pos(bs, 1200);
    row("a SetLength(1100) with pos 1200", set_len(bs, 1100));
    state("a after SetLength(1100)", bs);
    (void)hr(MfIface::ByteStream, bs, Close);
    (void)release(MfIface::ByteStream, bs);
    known();
    std::tie(h, bs) = create(3, 0, 0, p);
    (void)rw(bs, Write, b, 10);
    state("b after Write 10 at 0", bs);
    row("b SetLength(500)", set_len(bs, 500));
    state("b after SetLength(500)", bs);
    (void)hr(MfIface::ByteStream, bs, Close);
    (void)release(MfIface::ByteStream, bs);
    known();
    std::tie(h, bs) = create(3, 0, 0, p);
    (void)set_pos(bs, 990);
    (void)rw(bs, Write, b, 64);
    state("c after Write 64 at 990", bs);
    row("c SetLength(500)", set_len(bs, 500));
    state("c after SetLength(500)", bs);
    row("c Flush", hr(MfIface::ByteStream, bs, Flush));
    state("c after Flush", bs);
    row("c SetLength(600)", set_len(bs, 600));
    state("c after SetLength(600)", bs);
    (void)set_pos(bs, 0);
    (void)rw(bs, Write, b, 4);
    state("c after Write 4 at 0", bs);
    (void)set_pos(bs, 1100);
    (void)rw(bs, Write, b, 4);
    state("c after Write 4 at 1100", bs);
    (void)hr(MfIface::ByteStream, bs, Close);
    (void)release(MfIface::ByteStream, bs);
    std::tie(h, bs) = create(1, 0, 0, p);
    state("c reopened", bs);
    (void)release(MfIface::ByteStream, bs);
    known();
    std::tie(h, bs) = create(3, 0, 0, p);
    (void)set_pos(bs, 990);
    (void)rw(bs, Write, b, 64);
    row("d Flush", hr(MfIface::ByteStream, bs, Flush));
    row("d SetLength(500)", set_len(bs, 500));
    state("d after Flush then SetLength(500)", bs);
    (void)hr(MfIface::ByteStream, bs, Close);
    (void)release(MfIface::ByteStream, bs);
    known();
    std::tie(h, bs) = create(3, 0, 0, p);
    {
        auto [h2, other] = create(1, 0, 0, p);
        u64 hh = 0;
        const u32 second = io->open(marshaler, p, 0x40000000u, 3, 3, 0, hh);
        put(fmt("e second writer open: %d", second == S_OK_HR ? 1 : 0));
        if (second == S_OK_HR) io->close(marshaler, hh);
        if (other) (void)release(MfIface::ByteStream, other);
    }
    (void)hr(MfIface::ByteStream, bs, Close);
    (void)release(MfIface::ByteStream, bs);
    compare(r, "Byte stream length");
}

TEST_P(MfByteStreamTest, IStreamAdaptersMatchRecording) {
    const Recording r = Recording::load("mf_platform_probe", is64 ? 64 : 32);
    // A guest IStream over 100 bytes (CreateStreamOnHGlobal in the probe)
    // that logs the calls the probe's LogStream logs.
    struct Mem { std::vector<u8> data; u64 pos{0}; std::string log; };
    auto mem = std::make_shared<Mem>();
    for (int i = 0; i < 100; ++i) mem->data.push_back(static_cast<u8>(i + 1));
    const GuestAddr ls = make_fake({IID_IStream, IID_ISequentialStream});
    auto logc = [mem](const std::string& s) { mem->log += (mem->log.empty() ? "" : ",") + s; };
    FakeGuestObject& f = fake(ls);
    const bool x64 = is64;
    f.slots[0] = [this, ls, logc](Marshaler& m, const u64* a, usize) {
        MfGuid iid{};
        (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), iid);
        if (iid == kIID_IUnknown || iid == IID_IStream || iid == IID_ISequentialStream) {
            (void)m.write_ptr(static_cast<GuestAddr>(a[2]), ls);
            std::lock_guard<std::mutex> lock(fake_mutex);
            ++fakes.at(ls).refs;
            return S_OK_HR;
        }
        logc("QI(" + guid_text(iid) + ")");
        (void)m.write_ptr(static_cast<GuestAddr>(a[2]), 0);
        return E_NOINTERFACE_HR;
    };
    f.slots[3] = [mem, logc](Marshaler& m, const u64* a, usize) {  // Read
        logc("Read");
        const u32 n = static_cast<u32>(a[2]);
        const u32 got = mem->pos >= mem->data.size() ? 0u : static_cast<u32>(std::min<u64>(n, mem->data.size() - mem->pos));
        if (got) (void)m.memory().write_bytes(static_cast<GuestAddr>(a[1]), mem->data.data() + mem->pos, got);
        mem->pos += got;
        if (a[3]) (void)m.write_u32(static_cast<GuestAddr>(a[3]), got);
        return S_OK_HR;
    };
    f.slots[4] = [mem, logc](Marshaler& m, const u64* a, usize) {  // Write
        logc("Write");
        const u32 n = static_cast<u32>(a[2]);
        if (mem->pos + n > mem->data.size()) mem->data.resize(mem->pos + n);
        (void)m.memory().read_bytes(static_cast<GuestAddr>(a[1]), mem->data.data() + mem->pos, n);
        mem->pos += n;
        if (a[3]) (void)m.write_u32(static_cast<GuestAddr>(a[3]), n);
        return S_OK_HR;
    };
    f.slots[5] = [mem, logc, x64](Marshaler& m, const u64* a, usize) {  // Seek
        logc("Seek");
        const i64 mv = static_cast<i64>(x64 ? a[1] : ((a[1] & 0xFFFFFFFFu) | (a[2] << 32)));
        const u32 origin = static_cast<u32>(x64 ? a[2] : a[3]);
        const GuestAddr np = static_cast<GuestAddr>(x64 ? a[3] : a[4]);
        const i64 base = origin == 0 ? 0 : origin == 1 ? static_cast<i64>(mem->pos) : static_cast<i64>(mem->data.size());
        mem->pos = static_cast<u64>(base + mv);
        if (np) (void)m.write_u64(np, mem->pos);
        return S_OK_HR;
    };
    f.slots[6] = [mem, logc, x64](Marshaler&, const u64* a, usize) {  // SetSize
        logc("SetSize");
        mem->data.resize(x64 ? a[1] : ((a[1] & 0xFFFFFFFFu) | (a[2] << 32)));
        return S_OK_HR;
    };
    f.slots[8] = [logc](Marshaler&, const u64*, usize) { logc("Commit"); return S_OK_HR; };
    f.slots[12] = [this, mem, logc, x64](Marshaler& m, const u64* a, usize) {  // Stat
        logc(fmt("Stat(%u)", static_cast<u32>(a[2])));
        const GuestAddr p = static_cast<GuestAddr>(a[1]);
        (void)m.write_ptr(p, 0);
        if (a[2] == 0) {  // STATFLAG_DEFAULT: a name in CoTaskMem
            const GuestAddr name = mgr.services().task_alloc(4);
            (void)m.write_u32(name, 0);
            (void)m.write_ptr(p, name);
        }
        (void)m.write_u64(p + (x64 ? 16u : 8u), mem->data.size());
        return S_OK_HR;
    };
    auto flush_log = [&](const std::string& name) {
        put(name + " calls: " + (mem->log.empty() ? std::string("none") : mem->log));
        mem->log.clear();
    };
    GuestAddr po = out_ptr();
    u32 h = mgr.byte_streams().create_on_stream(marshaler, ls, po, false);
    flush_log("MFCreateMFByteStreamOnStream");
    GuestAddr bs = h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(po)) : 0;
    bs_facts("MFCreateMFByteStreamOnStream", h, bs);
    flush_log("on-stream GetCapabilities/GetLength/GetCurrentPosition");
    ASSERT_NE(bs, 0u);
    const GuestAddr buf = alloc(20);
    auto [h1, g1] = rw(bs, Read, buf, 10, 0);
    put(fmt("Read 10 -> %08x got=%u first=%u", h1, g1, memory.read_u8(buf).value()));
    flush_log("on-stream Read");
    const GuestAddr pp = alloc(8);
    h = seek(bs, 0, 50, 0, pp);
    put(fmt("Seek(msoBegin, 50) -> %08x pos=%llu", h, static_cast<unsigned long long>(rd64(pp))));
    flush_log("on-stream Seek");
    auto [h2, g2] = rw(bs, Write, buf, 5, 0);
    put(fmt("Write 5 -> %08x put=%u", h2, g2));
    flush_log("on-stream Write");
    row("SetLength(200)", set_len(bs, 200));
    flush_log("on-stream SetLength");
    row("Flush", hr(MfIface::ByteStream, bs, Flush));
    flush_log("on-stream Flush");
    {
        auto [qh, at] = qi(MfIface::ByteStream, bs, MfObjectTable::iid(MfIface::Attributes));
        row("bytestream on stream QI IID_IMFAttributes", qh);
        if (at) (void)mgr.table().release(marshaler, at);
        auto [qh2, st] = qi(MfIface::ByteStream, bs, IID_IStream);
        row(std::string("bytestream on stream QI ") + guid_text(IID_IStream), qh2);
    }
    flush_log("on-stream QI");
    row("Close", hr(MfIface::ByteStream, bs, Close));
    flush_log("on-stream Close");
    EXPECT_EQ(release(MfIface::ByteStream, bs), 0u);
    flush_log("on-stream Release");
    rowv("logged stream refcount after release", S_OK_HR, fake_refs(ls));
    {
        h = mgr.byte_streams().create_on_stream(marshaler, 0, out_ptr(), false);
        if (pending_av()) { clear_pending(); put("MFCreateMFByteStreamOnStream(NULL): exception c0000005"); }
        else row("MFCreateMFByteStreamOnStream(NULL)", h);
    }
    po = out_ptr();
    h = mgr.byte_streams().create_on_stream(marshaler, ls, po, true);
    flush_log("MFCreateMFByteStreamOnStreamEx(IStream)");
    bs = h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(po)) : 0;
    bs_facts("MFCreateMFByteStreamOnStreamEx(IStream)", h, bs);
    mem->log.clear();
    if (bs) (void)release(MfIface::ByteStream, bs);
    {
        const GuestAddr pu = make_fake();
        row("MFCreateMFByteStreamOnStreamEx(plain IUnknown)", mgr.byte_streams().create_on_stream(marshaler, pu, out_ptr(), true));
    }
    // IStream over an IMFByteStream.
    make_known_file();
    auto [hf, fbs] = create(3, 0, 0, path_known);
    ASSERT_EQ(hf, S_OK_HR);
    po = out_ptr();
    h = mgr.byte_streams().create_stream_on(marshaler, fbs, 0, po);
    row("MFCreateStreamOnMFByteStream", h);
    const GuestAddr st = static_cast<GuestAddr>(rd_ptr(po));
    {
        const u32 sz = is64 ? 80u : 72u;
        const GuestAddr ss = alloc(sz);
        fill(ss, sz, 0xCC);
        h = hr(MfIface::Stream, st, 12, {ss, 1});
        const u64 name = rd_ptr(ss);
        MfGuid clsid;
        std::memcpy(&clsid, read_bytes(ss + (is64 ? 56u : 48u), 16).data(), 16);
        put(fmt("Stat(NONAME) -> %08x type=%u size=%llu mode=0x%x name=%s clsid=%s statebits=%u", h,
                rd32(ss + (is64 ? 8u : 4u)), static_cast<unsigned long long>(rd64(ss + (is64 ? 16u : 8u))),
                rd32(ss + (is64 ? 48u : 40u)), name == 0 ? "null" : untouched_ptr(ss) ? "untouched" : "set",
                clsid == MfGuid{} ? "GUID_NULL" : "other", rd32(ss + (is64 ? 72u : 64u))));
        fill(ss, sz, 0);
        h = hr(MfIface::Stream, st, 12, {ss, 0});
        put(fmt("Stat(DEFAULT) -> %08x name=%s", h, rd_ptr(ss) ? "set" : "null"));
        const GuestAddr np = alloc(8);
        auto sseek = [&](i64 mv, u32 origin, GuestAddr out) {
            std::vector<u64> a;
            push64(a, static_cast<u64>(mv));
            a.push_back(origin);
            a.push_back(out);
            return hr(MfIface::Stream, st, 5, a);
        };
        h = sseek(10, 0, np);
        put(fmt("IStream Seek(10, SET) -> %08x pos=%llu", h, static_cast<unsigned long long>(rd64(np))));
        h = sseek(-5, 2, np);
        put(fmt("IStream Seek(-5, END) -> %08x pos=%llu", h, static_cast<unsigned long long>(rd64(np))));
        row("IStream Seek(origin 7)", sseek(0, 7, np));
        (void)sseek(0, 0, 0);
        const GuestAddr pg = alloc(4);
        h = hr(MfIface::Stream, st, 3, {buf, 20, pg});
        put(fmt("IStream Read 20 -> %08x got=%u first=%u", h, rd32(pg), memory.read_u8(buf).value()));
        h = hr(MfIface::Stream, st, 4, {buf, 4, pg});
        put(fmt("IStream Write 4 -> %08x put=%u", h, rd32(pg)));
        std::vector<u64> a;
        push64(a, 500);
        row("IStream SetSize(500)", hr(MfIface::Stream, st, 6, a));
        row("IStream Commit", hr(MfIface::Stream, st, 8, {0}));
        row("IStream Revert", hr(MfIface::Stream, st, 9));
        std::vector<u64> lk;
        push64(lk, 500);
        push64(lk, 500);
        lk.push_back(1);
        row("IStream LockRegion", hr(MfIface::Stream, st, 10, lk));
        const GuestAddr pcl = out_ptr();
        h = hr(MfIface::Stream, st, 13, {pcl});
        put(fmt("IStream Clone -> %08x %s", h, untouched_ptr(pcl) ? "untouched" : rd_ptr(pcl) ? "set" : "null"));
        if (h == S_OK_HR) (void)release(MfIface::Stream, static_cast<GuestAddr>(rd_ptr(pcl)));
        auto [q1, p1] = qi(MfIface::Stream, st, MfObjectTable::iid(MfIface::ByteStream));
        row("stream on bytestream QI IID_IMFByteStream", q1);
        auto [q2, p2] = qi(MfIface::Stream, st, MfObjectTable::iid(MfIface::Attributes));
        row("stream on bytestream QI IID_IMFAttributes", q2);
        rowv("bytestream refcount held by stream", S_OK_HR, refcount(fbs));
        (void)release(MfIface::Stream, st);
    }
    {
        po = out_ptr();
        h = mgr.byte_streams().create_stream_on(marshaler, fbs, put_guid(IID_IStream), po);
        row("MFCreateStreamOnMFByteStreamEx(IID_IStream)", h);
        if (h == S_OK_HR) (void)release(MfIface::Stream, static_cast<GuestAddr>(rd_ptr(po)));
        row("MFCreateStreamOnMFByteStreamEx(IID_IMFAttributes)",
            mgr.byte_streams().create_stream_on(marshaler, fbs, put_guid(MfObjectTable::iid(MfIface::Attributes)), out_ptr()));
    }
    {
        po = out_ptr();
        h = mgr.byte_streams().create_wrapper(marshaler, fbs, po);
        const GuestAddr w = h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(po)) : 0;
        bs_facts("MFCreateMFByteStreamWrapper(file)", h, w);
        auto [qh, at] = qi(MfIface::ByteStream, w, MfObjectTable::iid(MfIface::Attributes));
        row("wrapper QI IID_IMFAttributes", qh);
        if (at) (void)mgr.table().release(marshaler, at);
        put(std::string("wrapper identity: ") + (w == fbs ? "same" : "other"));
        rowv("inner refcount held by wrapper", S_OK_HR, refcount(fbs));
        (void)release(MfIface::ByteStream, w);
    }
    (void)hr(MfIface::ByteStream, fbs, Close);
    EXPECT_EQ(release(MfIface::ByteStream, fbs), 0u);
    compare(r, "IMFByteStream on IStream");
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfByteStreamTest, AsyncReadWriteAndCreateMatchRecording) {
    const Recording r = Recording::load("mf_platform_probe", is64 ? 64 : 32);
    make_known_file();
    auto [hc, bs] = create(3, 0, 0, path_known);
    ASSERT_EQ(hc, S_OK_HR);
    struct Log { std::atomic<int> invoked{0}; std::atomic<bool> worker{true}; u32 end{0x7777}; u32 count{0}; };
    auto log = std::make_shared<Log>();
    bool write_mode = false;
    const GuestAddr cb = make_fake({kIID_IMFAsyncCallback});
    fake(cb).slots[3] = [](Marshaler&, const u64*, usize) { return E_NOTIMPL_HR; };
    fake(cb).slots[4] = [this, log, &write_mode](Marshaler&, const u64* a, usize) {  // Invoke
        if (!MfWorkQueues::on_worker_thread()) log->worker = false;
        const GuestAddr res = static_cast<GuestAddr>(a[1]);
        (void)mgr.table().add_ref(res);  // kept for the End* call the test makes
        {
            std::lock_guard<std::mutex> lock(end_mutex);
            end_calls.push_back({res, write_mode});
        }
        ++log->invoked;
        return S_OK_HR;
    };
    const GuestAddr b0 = alloc(200), b1 = alloc(200);
    u32 h = hr(MfIface::ByteStream, bs, BeginRead, {b0, 100, cb, 0});
    row("BeginRead 100", h);
    ASSERT_TRUE(eventually([&] { return log->invoked.load() == 1; }, 5000));
    {
        std::lock_guard<std::mutex> lock(end_mutex);
        ASSERT_EQ(end_calls.size(), 1u);
    }
    const GuestAddr pc = alloc(4);
    const u32 e = hr(MfIface::ByteStream, bs, EndRead, {end_calls[0].first, pc});
    EXPECT_EQ(fmt("invoked=%d thread=%s apartment=APTTYPE_MTA end=%08x count=%u first=%u", log->invoked.load(),
                  log->worker ? "different" : "same", e, rd32(pc), memory.read_u8(b0).value()),
              r.fact("BeginRead invoke: "));
    EXPECT_EQ(std::to_string(q(bs, GetCurrentPosition, nullptr, 0)), r.row("position after BeginRead 100").rest);
    {
        const GuestAddr ro = out_ptr();
        ASSERT_EQ(mgr.async().create_result(marshaler, 0, cb, 0, ro), S_OK_HR);
        const GuestAddr foreign = static_cast<GuestAddr>(rd_ptr(ro));
        EXPECT_EQ(hr(MfIface::ByteStream, bs, EndRead, {foreign, pc}), r.row("EndRead(foreign result)").hr);
        (void)release(MfIface::AsyncResult, foreign);
    }
    // Two reads in flight: the second continues where the first ends.
    (void)set_pos(bs, 0);
    {
        std::lock_guard<std::mutex> lock(end_mutex);
        end_calls.clear();
    }
    log->invoked = 0;
    const u32 ha = hr(MfIface::ByteStream, bs, BeginRead, {b0, 100, cb, 0});
    const u32 hb = hr(MfIface::ByteStream, bs, BeginRead, {b1, 100, cb, 0});
    ASSERT_TRUE(eventually([&] { return log->invoked.load() == 2; }, 5000));
    u32 counts[2] = {0, 0};
    for (int i = 0; i < 2; ++i) {
        (void)hr(MfIface::ByteStream, bs, EndRead, {end_calls[i].first, pc});
        counts[i] = rd32(pc);
    }
    EXPECT_EQ(fmt("%08x %08x invoked=%d first_count=%u second_count=%u first_buf=%u second_buf=%u", ha, hb,
                  log->invoked.load(), counts[0], counts[1], memory.read_u8(b0).value(), memory.read_u8(b1).value()),
              r.row("two BeginRead").line.substr(std::string("two BeginRead -> ").size()));
    // An asynchronous write completes on the IO queue with its byte count
    // (the recorded row read the log before the completion arrived).
    {
        std::lock_guard<std::mutex> lock(end_mutex);
        end_calls.clear();
    }
    log->invoked = 0;
    write_mode = true;
    fill(b0, 50, 0x33);
    (void)set_pos(bs, 0);
    EXPECT_EQ(hr(MfIface::ByteStream, bs, BeginWrite, {b0, 50, cb, 0}), r.row("BeginWrite 50").hr);
    ASSERT_TRUE(eventually([&] { return log->invoked.load() == 1; }, 5000));
    EXPECT_EQ(hr(MfIface::ByteStream, bs, EndWrite, {end_calls[0].first, pc}), S_OK_HR);
    EXPECT_EQ(rd32(pc), 50u);
    // Close with a read pending: the read completes.
    {
        std::lock_guard<std::mutex> lock(end_mutex);
        end_calls.clear();
    }
    log->invoked = 0;
    write_mode = false;
    const u32 hbr = hr(MfIface::ByteStream, bs, BeginRead, {b0, 100, cb, 0});
    const u32 hcl = hr(MfIface::ByteStream, bs, Close);
    ASSERT_TRUE(eventually([&] { return log->invoked.load() == 1; }, 5000));
    EXPECT_EQ(fmt("%08x begin=%08x invoked=%d end=%08x", hcl, hbr, log->invoked.load(),
                  mgr.async().status_of(marshaler, end_calls[0].first)),
              r.row("Close with a read pending").line.substr(std::string("Close with a read pending -> ").size()));
    EXPECT_EQ(release(MfIface::ByteStream, bs), 0u);
    // MFBeginCreateFile / MFEndCreateFile / MFCancelCreateFile.
    {
        std::lock_guard<std::mutex> lock(end_mutex);
        end_calls.clear();
    }
    log->invoked = 0;
    GuestAddr cookie = out_ptr();
    h = mgr.byte_streams().begin_create_file(marshaler, 1, 0, 0, wstr(path_known), cb, 0, cookie);
    EXPECT_EQ(h, r.row("MFBeginCreateFile").hr);
    ASSERT_TRUE(eventually([&] { return log->invoked.load() == 1; }, 5000));
    GuestAddr po = out_ptr();
    u32 eh = mgr.byte_streams().end_create_file(marshaler, end_calls[0].first, po);
    const GuestAddr created = eh == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(po)) : 0;
    EXPECT_EQ(fmt("invoked=%d thread=%s end=%08x stream=%s cookie=%s", log->invoked.load(), log->worker ? "different" : "same",
                  eh, created ? "set" : "null", rd_ptr(cookie) ? "set" : "null"),
              r.fact("MFBeginCreateFile invoke: "));
    bs_facts("  created", S_OK_HR, created);
    EXPECT_EQ(out.back(), r.find("  created")->line);
    out.clear();
    if (created) (void)release(MfIface::ByteStream, created);
    EXPECT_EQ(mgr.byte_streams().cancel_create_file(marshaler, static_cast<GuestAddr>(rd_ptr(cookie))),
              r.row("MFCancelCreateFile after completion").hr);
    (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(cookie)));
    // Cancelled at once: E_ABORT through the callback, no stream. A guest
    // can only cancel between the begin and the IO worker picking the item
    // up; the test holds the IO queue busy with a blocking item first.
    {
        std::lock_guard<std::mutex> lock(end_mutex);
        end_calls.clear();
    }
    log->invoked = 0;
    std::mutex gate;
    gate.lock();
    ASSERT_EQ(mgr.queues().put_host(marshaler, MfWorkQueues::kIo, [&gate](Marshaler&) { std::lock_guard<std::mutex> g(gate); }), S_OK_HR);
    cookie = out_ptr();
    h = mgr.byte_streams().begin_create_file(marshaler, 1, 0, 0, wstr(path_known), cb, 0, cookie);
    const u32 hcan = mgr.byte_streams().cancel_create_file(marshaler, static_cast<GuestAddr>(rd_ptr(cookie)));
    gate.unlock();
    ASSERT_TRUE(eventually([&] { return log->invoked.load() == 1; }, 5000));
    po = out_ptr();
    eh = mgr.byte_streams().end_create_file(marshaler, end_calls[0].first, po);
    EXPECT_EQ(fmt("%08x begin=%08x invoked=%d end=%08x stream=%s", hcan, h, log->invoked.load(), eh, rd_ptr(po) ? "set" : "null"),
              r.row("MFCancelCreateFile immediately").line.substr(std::string("MFCancelCreateFile immediately -> ").size()));
    (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(cookie)));
    {
        std::lock_guard<std::mutex> lock(end_mutex);
        end_calls.clear();
    }
    log->invoked = 0;
    h = mgr.byte_streams().begin_create_file(marshaler, 1, 0, 0, wstr(path_missing), cb, 0, out_ptr());
    ASSERT_TRUE(eventually([&] { return log->invoked.load() == 1; }, 5000));
    po = out_ptr();
    eh = mgr.byte_streams().end_create_file(marshaler, end_calls[0].first, po);
    EXPECT_EQ(fmt("%08x invoked=%d end=%08x", h, log->invoked.load(), eh),
              r.row("MFBeginCreateFile(missing)").line.substr(std::string("MFBeginCreateFile(missing) -> ").size()));
    log->invoked = 0;
    {
        std::lock_guard<std::mutex> lock(end_mutex);
        end_calls.clear();
    }
    EXPECT_EQ(mgr.byte_streams().begin_create_file(marshaler, 1, 0, 0, wstr(path_known), cb, 0, 0),
              r.row("MFBeginCreateFile(NULL cookie)").hr);
    ASSERT_TRUE(eventually([&] { return log->invoked.load() == 1; }, 5000));
    po = out_ptr();
    if (mgr.byte_streams().end_create_file(marshaler, end_calls[0].first, po) == S_OK_HR)
        (void)release(MfIface::ByteStream, static_cast<GuestAddr>(rd_ptr(po)));
    EXPECT_TRUE(eventually([&] { return io->open_count() == 0; }));
    EXPECT_EQ(log->worker.load(), true);
}

INSTANTIATE_TEST_SUITE_P(, MfByteStreamTest, ::testing::Bool(), bits_name);

} // namespace
