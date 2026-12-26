/// @file test_url_download.cpp
/// @brief URLDownloadToFile / URLDownloadToCacheFile against a local HTTP
///        server, with a host-side IBindStatusCallback. The call sequences
///        and HRESULTs are tests/oracle_data/urlmon_download_probe{32,64}.expected
///        (tools/oracle_probe/urlmon_download_probe.c on Windows 11).

#include <gtest/gtest.h>

#include <capsule/vfs/host_filesystem.hpp>
#include <capsule/vfs/vfs.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/networking/urlmon/urlmon.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/system/ntdll/heap/heap.hpp>
#include <winapi/system/ntdll/io/file.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/system/ntdll/vm/memory.hpp>
#include <vitreo/guid.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <zlib.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

namespace fs = std::filesystem;

constexpr u32 S_OK_ = 0, S_FALSE_ = 1;
constexpr u32 E_ABORT_ = 0x80004004u, E_FAIL_ = 0x80004005u, E_NOINTERFACE_ = 0x80004002u;
constexpr u32 E_INVALIDARG_ = 0x80070057u, E_OUTOFMEMORY_ = 0x8007000Eu;
constexpr u32 INET_E_RESOURCE_NOT_FOUND = 0x800C0005u, INET_E_OBJECT_NOT_FOUND = 0x800C0006u;
constexpr u32 INET_E_DOWNLOAD_FAILURE = 0x800C0008u, INET_E_UNKNOWN_PROTOCOL = 0x800C000Du;

/// One-request-per-connection HTTP server on 127.0.0.1.
class TestServer {
public:
    TestServer() {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        socklen_t len = sizeof(a);
        ::getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        ::listen(fd_, 16);
        thread_ = std::thread([this] { run(); });
    }
    ~TestServer() {
        stop_ = true;
        ::shutdown(fd_, SHUT_RDWR);
        ::close(fd_);
        if (thread_.joinable()) thread_.join();
    }
    u16 port() const { return port_; }
    int hits() const { return hits_.load(); }
    std::string last_request() { std::lock_guard l(mu_); return last_; }
    std::u16string url(const std::string& path) const {
        const std::string s = "http://127.0.0.1:" + std::to_string(port_) + path;
        return std::u16string(s.begin(), s.end());
    }

private:
    static void send_all(int c, const std::string& s) {
        usize off = 0;
        while (off < s.size()) {
            const auto n = ::send(c, s.data() + off, s.size() - off, 0);
            if (n <= 0) return;
            off += static_cast<usize>(n);
        }
    }
    void run() {
        while (!stop_) {
            const int c = ::accept(fd_, nullptr, nullptr);
            if (c < 0) return;
            std::string req;
            char buf[4096];
            while (req.find("\r\n\r\n") == std::string::npos) {
                const auto n = ::recv(c, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<usize>(n));
            }
            ++hits_;
            { std::lock_guard l(mu_); last_ = req; }
            const std::string path = req.substr(4, req.find(' ', 4) - 4);
            if (path == "/ok") {
                send_all(c, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 11\r\nConnection: close\r\n\r\nhello world");
            } else if (path == "/empty") {
                send_all(c, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            } else if (path == "/notfound") {
                send_all(c, "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: close\r\n\r\nnot found");
            } else if (path == "/err500") {
                send_all(c, "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 4\r\nConnection: close\r\n\r\noops");
            } else if (path == "/redirect") {
                send_all(c, "HTTP/1.1 302 Found\r\nLocation: /ok\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            } else if (path == "/named") {
                send_all(c, "HTTP/1.1 200 OK\r\nContent-Type: application/x-msdownload\r\nContent-Disposition: attachment; filename=\"setup-real.exe\"\r\nContent-Length: 4\r\nConnection: close\r\n\r\nMZ!!");
            } else if (path == "/short") {
                send_all(c, "HTTP/1.1 200 OK\r\nContent-Length: 100\r\nConnection: close\r\n\r\nonly ten b");
            } else if (path == "/gzip") {
                const std::string plain = "compressed body";
                z_stream z{};
                deflateInit2(&z, 9, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY);
                std::vector<u8> out(256);
                z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(plain.data()));
                z.avail_in = static_cast<uInt>(plain.size());
                z.next_out = out.data();
                z.avail_out = static_cast<uInt>(out.size());
                deflate(&z, Z_FINISH);
                out.resize(z.total_out);
                deflateEnd(&z);
                send_all(c, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Encoding: gzip\r\nContent-Length: " +
                             std::to_string(out.size()) + "\r\nConnection: close\r\n\r\n" +
                             std::string(out.begin(), out.end()));
            } else {
                send_all(c, "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            }
            ::shutdown(c, SHUT_WR);
            usleep(20000);
            ::close(c);
        }
    }
    int fd_ = -1;
    u16 port_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<int> hits_{0};
    std::mutex mu_;
    std::string last_;
    std::thread thread_;
};

/// A host IBindStatusCallback: fake guest vtable whose slots the guest
/// caller dispatches to a recorder.
struct Event {
    std::string what;
    u32 a = 0, b = 0, c = 0;
    std::u16string text;
};

class UrlDownload : public ::testing::TestWithParam<bool> {
protected:
    // Kept clear of the process heap the manager allocates from.
    static constexpr GuestAddr kData = 0x6000000, kStack = 0x6010000;
    static constexpr GuestAddr kCallback = 0x6008000, kVtable = 0x6008100, kFns = 0x7F000000;

    void SetUp() override {
        root = fs::temp_directory_path() / ("vitreo-urldownload-" + std::to_string(::getpid()) + (x64() ? "-64" : "-32"));
        fs::remove_all(root);
        fs::create_directories(root / "dl");
        std::ofstream(root / "dl" / "source.txt") << "file scheme source";
        ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root.string())).is_ok());
        ASSERT_TRUE(memory.map_region(kData, 0x12000, MemoryProtection::ReadWrite).is_ok());
        // The callback object: vtable pointer, then 11 slots.
        if (x64()) (void)memory.write_u64(kCallback, kVtable); else (void)memory.write_u32(kCallback, static_cast<u32>(kVtable));
        for (u32 i = 0; i < 11; ++i) {
            if (x64()) (void)memory.write_u64(kVtable + i * 8, kFns + i * 16);
            else (void)memory.write_u32(kVtable + i * 4, static_cast<u32>(kFns + i * 16));
        }
        UrlmonManager::Services s;
        s.files = &files;
        s.heap = &heap;
        s.env = [](std::string_view name) -> std::optional<std::string> {
            if (name == "LOCALAPPDATA") return std::string("C:\\Users\\t\\AppData\\Local");
            return std::nullopt;
        };
        s.current_directory = [] { return std::string("C:\\dl"); };
        s.call = [this](GuestAddr fn, const u64* args, usize n) -> u64 { return dispatch(fn, args, n); };
        mgr.set_services(std::move(s));
        exports = create_urlmon_thunks(mgr);
        // The IBinding vtable slots are the export rows' thunks in a real
        // process; here the fake addresses route to the manager directly.
        UrlmonManager::MethodThunks t{};
        t.binding_query_interface = 0x7E000000; t.binding_add_ref = 0x7E000010; t.binding_release = 0x7E000020;
        t.binding_abort = 0x7E000030; t.binding_suspend = 0x7E000040; t.binding_resume = 0x7E000050;
        t.binding_set_priority = 0x7E000060; t.binding_get_priority = 0x7E000070; t.binding_get_bind_result = 0x7E000080;
        mgr.set_method_thunks(t);
    }
    void TearDown() override { fs::remove_all(root); }
    bool x64() const { return GetParam(); }

    /// IBindStatusCallback: QI, AddRef, Release, OnStartBinding, GetPriority,
    /// OnLowResource, OnProgress, OnStopBinding, GetBindInfo,
    /// OnDataAvailable, OnObjectAvailable.
    u64 dispatch(GuestAddr fn, const u64* args, usize) {
        if (fn >= kFns && fn < kFns + 11 * 16) {
            const u32 slot = static_cast<u32>((fn - kFns) / 16);
            switch (slot) {
            case 0: {
                Guid iid{};
                (void)memory.read_bytes(args[1], reinterpret_cast<u8*>(&iid), 16);
                char text[64];
                std::snprintf(text, sizeof(text), "%08x", iid.data1);
                events.push_back({std::string("QI ") + text});
                const bool unk = iid.data1 == 0 && iid.data2 == 0;
                const bool bsc = iid.data1 == 0x79EAC9C1u;
                if (unk || bsc) {
                    if (x64()) (void)memory.write_u64(args[2], kCallback); else (void)memory.write_u32(args[2], static_cast<u32>(kCallback));
                    ++refs;
                    return S_OK_;
                }
                if (x64()) (void)memory.write_u64(args[2], 0); else (void)memory.write_u32(args[2], 0);
                return E_NOINTERFACE_;
            }
            case 1: return static_cast<u64>(++refs);
            case 2: return static_cast<u64>(--refs);
            case 3:
                events.push_back({"OnStartBinding", static_cast<u32>(args[1])});
                binding = args[2];
                return start_hr;
            case 6: {
                Event e{"OnProgress", static_cast<u32>(args[3]), static_cast<u32>(args[1]), static_cast<u32>(args[2])};
                if (args[4] != 0) {
                    for (u32 i = 0; i < 2048; ++i) {
                        const u16 ch = memory.read_u16(args[4] + i * 2).value_or(0);
                        if (!ch) break;
                        e.text.push_back(static_cast<char16_t>(ch));
                    }
                } else {
                    e.text = u"(null)";
                }
                events.push_back(e);
                if (abort_on_code != 0 && e.a == abort_on_code) { abort_on_code = 0; return E_ABORT_; }
                if (binding_abort_on_code != 0 && e.a == binding_abort_on_code) {
                    binding_abort_on_code = 0;
                    abort_hr = call_binding(0x7E000030);
                    abort_again_hr = call_binding(0x7E000030);
                }
                return S_OK_;
            }
            case 7:
                events.push_back({"OnStopBinding", static_cast<u32>(args[1])});
                return S_OK_;
            case 8: {
                const u32 size = memory.read_u32(args[2]).value_or(0);
                events.push_back({"GetBindInfo", memory.read_u32(args[1]).value_or(99), size});
                return bindinfo_hr;
            }
            case 9: events.push_back({"OnDataAvailable"}); return S_OK_;
            default: return S_OK_;
            }
        }
        ADD_FAILURE() << "unexpected guest call " << std::hex << fn;
        return E_FAIL_;
    }
    /// Calls an IBinding method thunk on a separate CPU (re-entrant from a callback).
    u32 call_binding(GuestAddr fn) {
        cpu::CpuState inner;
        if (x64()) inner.init_long_mode(); else inner.init_protected_mode();
        inner.gpr.rsp = kStack - 0x400;
        if (x64()) inner.gpr.rcx = binding; else (void)memory.write_u32(inner.gpr.rsp + 4, static_cast<u32>(binding));
        Marshaler inner_m{memory};
        inner_m.attach_cpu(inner);
        if (fn == 0x7E000030) mgr.impl_Binding_Abort(inner_m);
        return static_cast<u32>(inner.gpr.rax);
    }

    u32 call(const char* name, std::vector<u64> args) {
        cpu = cpu::CpuState{};
        if (x64()) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = kStack;
        for (usize i = 0; i < args.size(); ++i) {
            if (x64()) {
                if (i == 0) cpu.gpr.rcx = args[i];
                else if (i == 1) cpu.gpr.rdx = args[i];
                else if (i == 2) cpu.gpr.r8 = args[i];
                else if (i == 3) cpu.gpr.r9 = args[i];
                else (void)memory.write_u64(kStack + 0x28 + (i - 4) * 8, args[i]);
            } else {
                (void)memory.write_u32(kStack + 4 + i * 4, static_cast<u32>(args[i]));
            }
        }
        marshaler.attach_cpu(cpu);
        for (auto& e : exports.entries) {
            if (e.name == name) { e.handler(marshaler); return static_cast<u32>(cpu.gpr.rax); }
        }
        ADD_FAILURE() << name;
        return ~0u;
    }
    GuestAddr wstr(GuestAddr at, const std::u16string& s) {
        for (usize i = 0; i < s.size(); ++i) (void)memory.write_u16(at + i * 2, s[i]);
        (void)memory.write_u16(at + s.size() * 2, 0);
        return at;
    }
    std::u16string rwstr(GuestAddr at) {
        std::u16string out;
        for (u32 i = 0; i < 2048; ++i) {
            const u16 c = memory.read_u16(at + i * 2).value_or(0);
            if (!c) break;
            out.push_back(static_cast<char16_t>(c));
        }
        return out;
    }
    u32 download(const std::u16string& url, const std::u16string& file, bool with_callback) {
        events.clear();
        return call("URLDownloadToFileW", {0, wstr(kData + 0x100, url), file.empty() ? 0 : wstr(kData + 0x1100, file), 0,
                                            with_callback ? kCallback : 0});
    }
    std::vector<u32> progress_codes() const {
        std::vector<u32> codes;
        for (const auto& e : events) if (e.what == "OnProgress") codes.push_back(e.a);
        return codes;
    }
    std::vector<std::string> sequence() const {
        std::vector<std::string> s;
        for (const auto& e : events) if (e.what.rfind("QI", 0) != 0) s.push_back(e.what);
        return s;
    }
    u32 stop_hr() const {
        for (const auto& e : events) if (e.what == "OnStopBinding") return e.a;
        return 0xFFFFFFFFu;
    }
    std::string host_file(const std::string& name) {
        std::ifstream in(root / "dl" / name, std::ios::binary);
        if (!in) return "<absent>";
        return std::string(std::istreambuf_iterator<char>(in), {});
    }

    fs::path root;
    capsule::Vfs vfs;
    GuestMemory memory;
    HandleTable handles;
    VirtualMemoryManager vmm{memory};
    HeapManager heap{vmm, memory, handles};
    FileManager files{vfs, handles, memory};
    cpu::CpuState cpu;
    Marshaler marshaler{memory};
    UrlmonManager mgr{memory};
    DllExports exports;
    TestServer server;

    std::vector<Event> events;
    int refs = 1;
    u64 binding = 0;
    u32 start_hr = S_OK_;
    u32 bindinfo_hr = S_OK_;
    u32 abort_on_code = 0;
    u32 binding_abort_on_code = 0;
    u32 abort_hr = 0, abort_again_hr = 0;
};

TEST_P(UrlDownload, ArgumentAndSchemeErrors) {
    EXPECT_EQ(call("URLDownloadToFileW", {0, 0, wstr(kData + 0x1100, u"x.bin"), 0, kCallback}), E_INVALIDARG_);
    for (const char16_t* bad : {u"", u"notaurl", u"foo://bar/baz"}) {
        set_last_error(0xDEAD);
        EXPECT_EQ(download(bad, u"x.bin", true), INET_E_UNKNOWN_PROTOCOL);
        EXPECT_EQ(get_last_error(), 2u);
        EXPECT_TRUE(events.empty());
    }
}

TEST_P(UrlDownload, SuccessCallSequenceAndRequest) {
    ASSERT_EQ(download(server.url("/ok"), u"ok.txt", true), S_OK_);
    EXPECT_EQ(host_file("ok.txt"), "hello world");
    // probe "nocache-cb": GetBindInfo(0, cbSize), OnStartBinding(0xFF),
    // PROXYDETECTING, CONNECTING, SENDINGREQUEST, MIMETYPE, BEGIN, CACHEFILE,
    // END, OnStopBinding(S_FALSE).
    ASSERT_FALSE(events.empty());
    EXPECT_EQ(events[0].what, "GetBindInfo");
    EXPECT_EQ(events[0].a, 0u);
    EXPECT_EQ(events[0].b, x64() ? 128u : 84u);
    EXPECT_EQ(sequence().front(), "GetBindInfo");
    EXPECT_EQ(progress_codes(), (std::vector<u32>{32, 2, 11, 13, 4, 14, 6}));
    EXPECT_EQ(stop_hr(), S_FALSE_);
    std::vector<std::string> qis;
    for (const auto& e : events) if (e.what.rfind("QI", 0) == 0) qis.push_back(e.what);
    EXPECT_EQ(qis, (std::vector<std::string>{"QI 79eac9e4", "QI 6d5140c1", "QI 79eac9e4", "QI af0ff408",
                                             "QI 79eac9d2", "QI 4f9f9fcb", "QI 79eac9d5", "QI 79eac9d2"}));
    for (const auto& e : events) {
        if (e.what == "OnStartBinding") EXPECT_EQ(e.a, 0xFFu);
        if (e.what == "OnProgress" && e.a == 2) EXPECT_EQ(e.text, u"127.0.0.1");
        if (e.what == "OnProgress" && e.a == 13) EXPECT_EQ(e.text, u"text/plain");
        if (e.what == "OnProgress" && e.a == 4) { EXPECT_EQ(e.b, 11u); EXPECT_EQ(e.c, 11u); EXPECT_EQ(e.text, server.url("/ok")); }
        if (e.what == "OnProgress" && e.a == 14) {
            EXPECT_EQ(e.text, u"C:\\Users\\t\\AppData\\Local\\Microsoft\\Windows\\INetCache\\IE\\ok[1].txt");
        }
    }
    EXPECT_EQ(refs, 1);
    const std::string req = server.last_request();
    EXPECT_EQ(req.rfind("GET /ok HTTP/1.1\r\n", 0), 0u);
    EXPECT_NE(req.find("Accept: */*\r\n"), std::string::npos);
    EXPECT_EQ(req.find("UA-CPU: AMD64\r\n") != std::string::npos, x64());
    EXPECT_NE(req.find("Accept-Encoding: gzip, deflate\r\n"), std::string::npos);
    EXPECT_NE(req.find(x64() ? "User-Agent: Mozilla/4.0 (compatible; MSIE 7.0; Windows NT 6.2; Win64; x64; Trident/7.0"
                             : "User-Agent: Mozilla/4.0 (compatible; MSIE 7.0; Windows NT 6.2; WOW64; Trident/7.0"),
              std::string::npos);
    EXPECT_NE(req.find("Connection: Keep-Alive\r\n"), std::string::npos);
    // The cache copy has the next free index.
    ASSERT_EQ(download(server.url("/ok"), u"ok2.txt", true), S_OK_);
    for (const auto& e : events) {
        if (e.what == "OnProgress" && e.a == 14) EXPECT_NE(e.text.find(u"ok[2].txt"), std::u16string::npos);
    }
}

TEST_P(UrlDownload, HttpErrorsAndUnreachable) {
    EXPECT_EQ(download(server.url("/notfound"), u"nf.bin", true), INET_E_OBJECT_NOT_FOUND);
    EXPECT_EQ(stop_hr(), INET_E_OBJECT_NOT_FOUND);
    EXPECT_EQ(progress_codes(), (std::vector<u32>{32, 2, 11}));
    EXPECT_EQ(host_file("nf.bin"), "<absent>");
    EXPECT_EQ(download(server.url("/err500"), u"e.bin", false), INET_E_DOWNLOAD_FAILURE);
    EXPECT_EQ(download(u"http://127.0.0.1:1/x", u"r.bin", true), INET_E_RESOURCE_NOT_FOUND);
    EXPECT_EQ(stop_hr(), INET_E_RESOURCE_NOT_FOUND);
}

TEST_P(UrlDownload, RedirectShortAndEncodedBodies) {
    ASSERT_EQ(download(server.url("/redirect"), u"redir.txt", true), S_OK_);
    EXPECT_EQ(host_file("redir.txt"), "hello world");
    EXPECT_EQ(progress_codes(), (std::vector<u32>{32, 2, 11, 64, 3, 32, 2, 11, 13, 4, 14, 6}));
    for (const auto& e : events) {
        if (e.what == "OnProgress" && e.a == 64) EXPECT_EQ(e.text, u"302");
        if (e.what == "OnProgress" && e.a == 3) EXPECT_EQ(e.text, server.url("/ok"));
    }
    ASSERT_EQ(download(server.url("/short"), u"short.bin", false), S_OK_);
    EXPECT_EQ(host_file("short.bin"), "only ten b");
    ASSERT_EQ(download(server.url("/gzip"), u"gz.txt", false), S_OK_);
    EXPECT_EQ(host_file("gz.txt"), "compressed body");
    // Attachment: CONTENTDISPOSITIONATTACH before MIMETYPE, the cache name
    // from the header.
    ASSERT_EQ(download(server.url("/named"), u"named.bin", true), S_OK_);
    EXPECT_EQ(progress_codes(), (std::vector<u32>{32, 2, 11, 26, 13, 4, 14, 6}));
    for (const auto& e : events) {
        if (e.what == "OnProgress" && e.a == 26) EXPECT_NE(e.text.find(u"setup-real[1].exe"), std::u16string::npos);
        if (e.what == "OnProgress" && e.a == 13) EXPECT_EQ(e.text, u"application/x-msdownload");
    }
}

TEST_P(UrlDownload, EmptyBodyAndUnwritableDestinations) {
    ASSERT_EQ(download(server.url("/empty"), u"empty.bin", true), S_OK_);
    EXPECT_EQ(stop_hr(), S_OK_);
    EXPECT_EQ(host_file("empty.bin"), "<absent>");
    ASSERT_EQ(download(server.url("/ok"), u"C:\\dl\\no_such_dir\\x.txt", true), S_OK_);
    EXPECT_EQ(stop_hr(), E_ABORT_);
    EXPECT_EQ(download(server.url("/ok"), u"", false), S_OK_);   // NULL szFileName
    // An existing destination is replaced.
    std::ofstream(root / "dl" / "exists.txt") << "previous content that is longer";
    ASSERT_EQ(download(server.url("/ok"), u"exists.txt", false), S_OK_);
    EXPECT_EQ(host_file("exists.txt"), "hello world");
}

TEST_P(UrlDownload, AbortsAndFailedCallbacks) {
    // E_ABORT from the first OnProgress: E_ABORT, no request sent.
    const int hits = server.hits();
    abort_on_code = 32;
    EXPECT_EQ(download(server.url("/ok"), u"a1.txt", true), E_ABORT_);
    EXPECT_EQ(stop_hr(), E_ABORT_);
    EXPECT_EQ(server.hits(), hits);
    // At BEGINDOWNLOADDATA: S_OK, no file.
    abort_on_code = 4;
    EXPECT_EQ(download(server.url("/ok"), u"a2.txt", true), S_OK_);
    EXPECT_EQ(stop_hr(), E_ABORT_);
    EXPECT_EQ(host_file("a2.txt"), "<absent>");
    // IBinding::Abort at BEGINDOWNLOADDATA: S_OK then E_FAIL.
    binding_abort_on_code = 4;
    EXPECT_EQ(download(server.url("/ok"), u"a3.txt", true), S_OK_);
    EXPECT_EQ(abort_hr, S_OK_);
    EXPECT_EQ(abort_again_hr, E_FAIL_);
    EXPECT_EQ(stop_hr(), E_ABORT_);
    EXPECT_EQ(host_file("a3.txt"), "<absent>");
    // OnStartBinding E_FAIL: returned, OnStopBinding(INET_E_DOWNLOAD_FAILURE).
    start_hr = E_FAIL_;
    EXPECT_EQ(download(server.url("/ok"), u"a4.txt", true), E_FAIL_);
    EXPECT_EQ(stop_hr(), INET_E_DOWNLOAD_FAILURE);
    start_hr = E_ABORT_;
    EXPECT_EQ(download(server.url("/ok"), u"a5.txt", true), E_ABORT_);
    EXPECT_EQ(stop_hr(), E_ABORT_);
    start_hr = S_OK_;
    // GetBindInfo failure: returned without OnStopBinding.
    bindinfo_hr = E_ABORT_;
    EXPECT_EQ(download(server.url("/ok"), u"a6.txt", true), E_ABORT_);
    EXPECT_EQ(stop_hr(), 0xFFFFFFFFu);
    EXPECT_EQ(sequence(), (std::vector<std::string>{"GetBindInfo"}));
    bindinfo_hr = S_OK_;
    EXPECT_EQ(refs, 1);
}

TEST_P(UrlDownload, FileUrls) {
    ASSERT_EQ(download(u"file:///C:/dl/source.txt", u"copy.txt", true), S_OK_);
    EXPECT_EQ(host_file("copy.txt"), "file scheme source");
    EXPECT_EQ(progress_codes(), (std::vector<u32>{11, 13, 4, 14, 6}));
    EXPECT_EQ(stop_hr(), S_FALSE_);
    ASSERT_EQ(download(u"C:\\dl\\source.txt", u"copy2.txt", false), S_OK_);
    EXPECT_EQ(host_file("copy2.txt"), "file scheme source");
    set_last_error(0);
    EXPECT_EQ(download(u"file:///C:/no/such/file.txt", u"copy3.txt", true), INET_E_RESOURCE_NOT_FOUND);
    EXPECT_EQ(stop_hr(), INET_E_RESOURCE_NOT_FOUND);
    EXPECT_NE(get_last_error(), 0u);
}

TEST_P(UrlDownload, CacheFile) {
    const GuestAddr buf = kData + 0x2000;
    std::vector<u8> fill(64, 0xCC);
    (void)memory.write_bytes(buf, fill.data(), fill.size());
    // cchFileName 0: E_OUTOFMEMORY before anything, the buffer untouched.
    EXPECT_EQ(call("URLDownloadToCacheFileW", {0, wstr(kData + 0x100, server.url("/ok")), buf, 0, 0, 0}), E_OUTOFMEMORY_);
    EXPECT_EQ(memory.read_u16(buf).value_or(0), 0xCCCCu);
    ASSERT_EQ(call("URLDownloadToCacheFileW", {0, wstr(kData + 0x100, server.url("/ok")), buf, 260, 0, kCallback}), S_OK_);
    EXPECT_EQ(rwstr(buf).find(u"C:\\Users\\t\\AppData\\Local\\Microsoft\\Windows\\INetCache\\IE\\ok["), 0u);
    EXPECT_EQ(stop_hr(), S_OK_);
    (void)memory.write_bytes(buf, fill.data(), fill.size());
    EXPECT_EQ(call("URLDownloadToCacheFileW", {0, wstr(kData + 0x100, server.url("/ok")), buf, 5, 0, 0}), E_OUTOFMEMORY_);
    EXPECT_EQ(memory.read_u16(buf).value_or(1), 0u);
    EXPECT_EQ(call("URLDownloadToCacheFileW", {0, 0, buf, 260, 0, 0}), E_INVALIDARG_);
    EXPECT_EQ(call("URLDownloadToCacheFileW", {0, wstr(kData + 0x100, server.url("/notfound")), buf, 260, 0, 0}),
              INET_E_OBJECT_NOT_FOUND);
    // A file: URL names the file itself.
    ASSERT_EQ(call("URLDownloadToCacheFileW", {0, wstr(kData + 0x100, u"file:///C:/dl/source.txt"), buf, 260, 0, 0}), S_OK_);
    EXPECT_EQ(rwstr(buf), u"C:\\dl\\source.txt");
}

INSTANTIATE_TEST_SUITE_P(Bitness, UrlDownload, ::testing::Values(false, true));

}  // namespace
