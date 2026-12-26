/// @file test_winhttp_auth.cpp
/// @brief WinHTTP authentication (WinHttpQueryAuthSchemes,
///        WinHttpSetCredentials), the HTTP date helpers, WinHttpCheckPlatform,
///        WinHttpWebSocketQueryCloseStatus, DllCanUnloadNow /
///        DllGetClassObject and the export table, both guest modes.
///
/// Expected values: tests/oracle_data/winhttp_auth_schemes_probe{64,32}
/// .expected, winhttp_misc_exports_probe{64,32}.expected (recorded on
/// Windows 11 by tools/oracle_probe/winhttp_{auth_schemes,misc_exports}
/// _probe.c; x86 = x64) and winhttp_exports.{x64,x86}.txt (the real DLL's
/// export table). Each check quotes its probe line.

#include <gtest/gtest.h>

#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/networking/winhttp/winhttp.hpp"

#include <fstream>
#include <future>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

ExportEntry* find_export(DllExports& exports, const std::string& name) {
    for (auto& entry : exports.entries)
        if (entry.name == name) return &entry;
    return nullptr;
}

class WinHttpAuthTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        ASSERT_TRUE(memory.map_region(0x10000, 0x10000, MemoryProtection::ReadWrite).is_ok());
        marshaler.attach_cpu(cpu);
        exports = create_winhttp_thunks(manager);
    }
    bool wide() const { return GetParam(); }

    u64 call(const char* name, std::initializer_list<u64> args) {
        if (wide()) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = 0x1F000;
        u64* registers[] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
        unsigned index = 0;
        for (u64 value : args) {
            if (wide() && index < 4) *registers[index] = value;
            else if (wide()) (void)memory.write_u64(cpu.gpr.rsp + 0x28 + (index - 4) * 8, value);
            else (void)memory.write_u32(cpu.gpr.rsp + 4 + index * 4, static_cast<u32>(value));
            ++index;
        }
        auto* entry = find_export(exports, name);
        EXPECT_NE(entry, nullptr) << name;
        if (!entry) return 0;
        entry->handler(marshaler);
        return wide() ? cpu.gpr.rax : static_cast<u32>(cpu.gpr.rax);
    }

    GuestAddr wstr(GuestAddr at, const char16_t* text) {
        usize i = 0;
        for (; text[i]; ++i) (void)memory.write_u16(at + 2 * i, text[i]);
        (void)memory.write_u16(at + 2 * i, 0);
        return at;
    }

    u32 open_request() {
        const u32 session = static_cast<u32>(call("WinHttpOpen", {0, 1, 0, 0, 0}));
        session_ = session;
        connection_ = static_cast<u32>(call("WinHttpConnect", {session, wstr(0x10F00, u"127.0.0.1"), 80, 0}));
        return static_cast<u32>(call("WinHttpOpenRequest", {connection_, 0, 0, 0, 0, 0, 0}));
    }

    /// "label rc gle supported=.. first=.. target=.." as the probe prints it.
    std::string query(u32 request) {
        for (GuestAddr at : {0x10100u, 0x10104u, 0x10108u}) (void)memory.write_u32(at, 0);
        (void)memory.write_u32(0x10100, 0xAAAA);
        (void)memory.write_u32(0x10104, 0xBBBB);
        (void)memory.write_u32(0x10108, 0xCCCC);
        set_last_error(0xdead);
        const u64 ok = call("WinHttpQueryAuthSchemes", {request, 0x10100, 0x10104, 0x10108});
        char text[128];
        std::snprintf(text, sizeof(text), "%u %u supported=0x%x first=0x%x target=0x%x", static_cast<unsigned>(ok),
                      get_last_error(), memory.read_u32(0x10100).value(), memory.read_u32(0x10104).value(),
                      memory.read_u32(0x10108).value());
        return text;
    }

    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler marshaler{memory};
    WinHttpManager manager;
    DllExports exports;
    u32 session_ = 0, connection_ = 0;
};

std::map<std::string, std::string> expected(const char* file) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + file);
    std::map<std::string, std::string> lines;
    for (std::string line; std::getline(in, line);) {
        const auto space = line.find(' ');
        if (space == std::string::npos) continue;
        lines.emplace(line.substr(0, space), line.substr(space + 1));
    }
    return lines;
}

const char* auth_file(bool wide) { return wide ? "winhttp_auth_schemes_probe64.expected" : "winhttp_auth_schemes_probe32.expected"; }
const char* misc_file(bool wide) { return wide ? "winhttp_misc_exports_probe64.expected" : "winhttp_misc_exports_probe32.expected"; }

}  // namespace

// Defined in test_winhttp.cpp (it holds the manager's test accessor).
namespace vitreo::winapi::inline winhttp {
void auth_test_set_response(WinHttpManager& manager, u32 request, int status,
                            std::vector<std::pair<std::string, std::string>> fields);
}

TEST_P(WinHttpAuthTest, QueryAuthSchemesMatchesWindows) {
    const auto want = expected(auth_file(wide()));
    const u32 request = open_request();
    // "null-handle", "session-handle", "connect-handle", "before-send".
    EXPECT_EQ(query(0), want.at("null-handle"));
    EXPECT_EQ(query(session_), want.at("session-handle"));
    EXPECT_EQ(query(connection_), want.at("connect-handle"));
    EXPECT_EQ(query(request), want.at("before-send"));
    struct Case {
        const char* label;
        int status;
        std::vector<std::pair<std::string, std::string>> fields;
    };
    const std::vector<Case> cases = {
        {"ok-query", 200, {}},
        {"multi-query", 401, {{"WWW-Authenticate", "Digest realm=\"r\", nonce=\"n\", qop=\"auth\""},
                              {"WWW-Authenticate", "Negotiate"}, {"WWW-Authenticate", "NTLM"},
                              {"WWW-Authenticate", "Basic realm=\"r\""}}},
        {"basic-query", 401, {{"WWW-Authenticate", "Basic realm=\"r\""}}},
        {"lower-query", 401, {{"www-authenticate", "basic realm=\"r\""},
                              {"WWW-Authenticate", "digest realm=\"r\", nonce=\"n\""}}},
        {"commalist-query", 401, {{"WWW-Authenticate", "Basic realm=\"a, NTLM\", Digest realm=\"b\", nonce=\"n\""}}},
        {"unknown-query", 401, {{"WWW-Authenticate", "Bearer realm=\"x\""}}},
        {"unknownfirst-query", 401, {{"WWW-Authenticate", "Bearer realm=\"x\""},
                                     {"WWW-Authenticate", "Basic realm=\"y\""}}},
        {"kerberos-query", 401, {{"WWW-Authenticate", "Kerberos"}}},
        {"passport-query", 401, {{"WWW-Authenticate", "Passport1.4 srealm=x"}}},
        {"noheader-query", 401, {}},
        {"empty-query", 401, {{"WWW-Authenticate", ""}}},
        {"proxy-query", 407, {{"Proxy-Authenticate", "Basic realm=\"p\""}, {"WWW-Authenticate", "NTLM"}}},
        {"proxynoheader-query", 407, {{"WWW-Authenticate", "Basic"}}},
        {"www-on-200-query", 200, {{"WWW-Authenticate", "Basic realm=\"r\""}}},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.label);
        auth_test_set_response(manager, request, c.status, c.fields);
        EXPECT_EQ(query(request), want.at(c.label));
    }
}

TEST_P(WinHttpAuthTest, SetCredentialsParameterRulesMatchWindows) {
    const auto want = expected(auth_file(wide()));
    const u32 request = open_request();
    const GuestAddr user = wstr(0x10200, u"user"), pw = wstr(0x10240, u"pw");
    const GuestAddr unicode = wstr(0x10280, u"u\x4e2d");
    struct Case {
        const char* label;
        u32 target, scheme;
        GuestAddr user, password;
    };
    const Case cases[] = {
        {"cred-pre-digest", 0, 8, user, pw},
        {"cred-pre-ntlm", 0, 2, user, pw},
        {"cred-pre-ntlm-null-user", 0, 2, 0, 0},
        {"cred-pre-negotiate-null-user", 0, 16, 0, 0},
        {"cred-pre-basic-null-user", 0, 1, 0, 0},
        {"cred-pre-combined-scheme", 0, 3, user, pw},
        {"cred-pre-scheme-zero", 0, 0, user, pw},
        {"cred-digest-null-user", 0, 8, 0, 0},
        {"cred-passport-null-user", 0, 4, 0, 0},
        {"cred-ntlm-null-password", 0, 2, user, 0},
        {"cred-digest-null-password", 0, 8, user, 0},
        {"cred-proxy-null-user-basic", 1, 1, 0, 0},
        {"cred-digest-unicode", 0, 8, unicode, pw},
        {"cred-proxy-basic", 1, 1, user, pw},
        {"cred-mismatch-negotiate", 0, 16, user, pw},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.label);
        set_last_error(0xdead);
        const u64 ok = call("WinHttpSetCredentials", {request, c.target, c.scheme, c.user, c.password, 0});
        EXPECT_EQ(std::to_string(ok) + " " + std::to_string(get_last_error()), want.at(c.label));
    }
}

namespace {

/// A loopback server answering each request with 200 and recording the
/// Authorization line it carried ("-" when none).
struct AuthServer {
    int listener = -1;
    u16 port = 0;
    std::future<std::vector<std::string>> seen;

    explicit AuthServer(int requests) {
        listener = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        (void)bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address));
        (void)listen(listener, 4);
        socklen_t length = sizeof(address);
        (void)getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length);
        port = ntohs(address.sin_port);
        seen = std::async(std::launch::async, [l = listener, requests] {
            std::vector<std::string> lines;
            for (int i = 0; i < requests; ++i) {
                pollfd event{l, POLLIN, 0};
                if (poll(&event, 1, 5000) != 1) break;
                const int client = accept(l, nullptr, nullptr);
                std::string request;
                char buffer[4096];
                while (request.find("\r\n\r\n") == std::string::npos) {
                    const ssize_t n = recv(client, buffer, sizeof(buffer), 0);
                    if (n <= 0) break;
                    request.append(buffer, static_cast<usize>(n));
                }
                const auto at = request.find("\r\nAuthorization:");
                lines.push_back(at == std::string::npos ? "-"
                                                        : request.substr(at + 2, request.find("\r\n", at + 2) - at - 2));
                const char response[] = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                (void)send(client, response, sizeof(response) - 1, 0);
                close(client);
            }
            close(l);
            return lines;
        });
    }
};

}  // namespace

TEST_P(WinHttpAuthTest, CredentialsServeOneSendAndOnlyBasicWritesAHeader) {
    // "cred-once-set" .. "wire /ok auth=[Authorization: Basic dXNlcjpwdw==]",
    // then "wire /ok auth=[-]" for the second send; "cred-replace-round":
    // the last Basic credential wins; "cred-basic-then-digest-round": a Digest
    // credential replaces it and adds nothing; "cred-proxy-round": proxy
    // credentials do not reach a direct server.
    AuthServer server(5);
    const u32 session = static_cast<u32>(call("WinHttpOpen", {0, 1, 0, 0, 0}));
    const u32 connection =
        static_cast<u32>(call("WinHttpConnect", {session, wstr(0x10F00, u"127.0.0.1"), server.port, 0}));
    const GuestAddr user = wstr(0x10200, u"user"), pw = wstr(0x10240, u"pw");
    const GuestAddr a = wstr(0x10280, u"a"), b = wstr(0x102C0, u"b"), c = wstr(0x10300, u"c"), d = wstr(0x10340, u"d");
    auto round = [&](u32 request) {
        EXPECT_EQ(call("WinHttpSendRequest", {request, 0, 0, 0, 0, 0, 0}), 1u);
        EXPECT_EQ(call("WinHttpReceiveResponse", {request, 0}), 1u);
    };
    u32 request = static_cast<u32>(call("WinHttpOpenRequest", {connection, 0, 0, 0, 0, 0, 0}));
    EXPECT_EQ(call("WinHttpSetCredentials", {request, 0, 1, user, pw, 0}), 1u);
    round(request);
    round(request);
    call("WinHttpCloseHandle", {request});
    request = static_cast<u32>(call("WinHttpOpenRequest", {connection, 0, 0, 0, 0, 0, 0}));
    EXPECT_EQ(call("WinHttpSetCredentials", {request, 0, 1, a, b, 0}), 1u);
    EXPECT_EQ(call("WinHttpSetCredentials", {request, 0, 1, c, d, 0}), 1u);
    round(request);
    call("WinHttpCloseHandle", {request});
    request = static_cast<u32>(call("WinHttpOpenRequest", {connection, 0, 0, 0, 0, 0, 0}));
    EXPECT_EQ(call("WinHttpSetCredentials", {request, 0, 1, a, b, 0}), 1u);
    EXPECT_EQ(call("WinHttpSetCredentials", {request, 0, 8, c, d, 0}), 1u);
    round(request);
    call("WinHttpCloseHandle", {request});
    request = static_cast<u32>(call("WinHttpOpenRequest", {connection, 0, 0, 0, 0, 0, 0}));
    EXPECT_EQ(call("WinHttpSetCredentials", {request, 1, 1, user, pw, 0}), 1u);
    round(request);
    call("WinHttpCloseHandle", {request});
    const std::vector<std::string> wire = server.seen.get();
    const std::vector<std::string> windows = {"Authorization: Basic dXNlcjpwdw==", "-", "Authorization: Basic Yzpk",
                                              "-", "-"};
    EXPECT_EQ(wire, windows);
    // NTLM / Negotiate / Passport need an SSP handshake: the send fails
    // loudly instead of sending without it.
    request = static_cast<u32>(call("WinHttpOpenRequest", {connection, 0, 0, 0, 0, 0, 0}));
    EXPECT_EQ(call("WinHttpSetCredentials", {request, 0, 2, user, pw, 0}), 1u);
    set_last_error(0);
    EXPECT_EQ(call("WinHttpSendRequest", {request, 0, 0, 0, 0, 0, 0}), 0u);
    EXPECT_EQ(get_last_error(), 12004u);
}

TEST_P(WinHttpAuthTest, HttpDateHelpersMatchWindows) {
    const auto want = expected(misc_file(wide()));
    // "check-platform 1 57005": TRUE, last error untouched.
    set_last_error(0xdead);
    EXPECT_EQ(std::to_string(call("WinHttpCheckPlatform", {})) + " " + std::to_string(get_last_error()),
              want.at("check-platform"));
    struct From {
        const char* label;
        u16 st[8];
    };
    const From from[] = {
        {"rfc", {1994, 11, 0, 6, 8, 49, 37, 0}},        {"wrong-dow", {1994, 11, 3, 6, 8, 49, 37, 999}},
        {"year-1601", {1601, 1, 1, 1, 0, 0, 0, 0}},     {"year-30827", {30827, 12, 0, 31, 23, 59, 59, 999}},
        {"month-0", {2024, 0, 0, 1, 0, 0, 0, 0}},       {"month-13", {2024, 13, 0, 1, 0, 0, 0, 0}},
        {"day-0", {2024, 1, 0, 0, 0, 0, 0, 0}},         {"feb-30", {2024, 2, 0, 30, 0, 0, 0, 0}},
        {"hour-24", {2024, 1, 0, 1, 24, 0, 0, 0}},      {"dow-7", {2024, 1, 7, 1, 0, 0, 0, 0}},
        {"year-99", {99, 1, 0, 1, 0, 0, 0, 0}},
    };
    // The "from" lines share a key prefix; index them by their label.
    std::map<std::string, std::string> from_lines, to_lines;
    {
        std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + misc_file(wide()));
        for (std::string line; std::getline(in, line);) {
            std::istringstream words(line);
            std::string kind, label;
            words >> kind >> label;
            std::string rest;
            std::getline(words, rest);
            if (kind == "from") from_lines[label] = rest.substr(1);
            if (kind == "to") to_lines[label] = rest.substr(1);
        }
    }
    for (const auto& f : from) {
        SCOPED_TRACE(f.label);
        for (unsigned i = 0; i < 8; ++i) (void)memory.write_u16(0x10100 + 2 * i, f.st[i]);
        for (unsigned i = 0; i < 64; ++i) (void)memory.write_u16(0x10200 + 2 * i, 0x7777);
        set_last_error(0xdead);
        const u64 ok = call("WinHttpTimeFromSystemTime", {0x10100, 0x10200});
        const u32 error = get_last_error();
        std::string text;
        int length = 0;
        while (length < 64) {
            const u16 v = memory.read_u16(0x10200 + 2 * length).value();
            if (v == 0 || v == 0x7777) break;
            text.push_back(static_cast<char>(v));
            ++length;
        }
        const bool nul = length < 64 && memory.read_u16(0x10200 + 2 * length).value() == 0;
        char line[160];
        std::snprintf(line, sizeof(line), "%u %u len=%d term=%s [%s]", static_cast<unsigned>(ok), error, length,
                      nul ? "nul" : "none", ok ? text.c_str() : "");
        EXPECT_EQ(line, from_lines.at(f.label));
    }
    set_last_error(0xdead);
    EXPECT_EQ(call("WinHttpTimeFromSystemTime", {0, 0x10200}), 0u);
    EXPECT_EQ(get_last_error(), 87u);  // "from null-time 0 87"
    EXPECT_EQ(call("WinHttpTimeFromSystemTime", {0x10100, 0}), 0u);
    EXPECT_EQ(get_last_error(), 87u);  // "from null-buffer 0 87"

    // HTTP-date forms and their measured failures (the outputs Windows
    // leaves on failure are not part of the contract compared here).
    const std::pair<const char*, const char16_t*> to[] = {
        {"rfc1123", u"Sun, 06 Nov 1994 08:49:37 GMT"}, {"rfc850", u"Sunday, 06-Nov-94 08:49:37 GMT"},
        {"rfc850-20", u"Monday, 06-Nov-20 08:49:37 GMT"}, {"rfc850-77", u"Monday, 06-Nov-77 08:49:37 GMT"},
        {"rfc850-4digit", u"Monday, 06-Nov-1994 08:49:37 GMT"}, {"rfc1123-dash-year", u"Sun, 06 Nov 94 08:49:37 GMT"},
        {"asctime-2digit", u"Sun Nov  6 08:49:37 94"}, {"yy-79", u"Sun, 06 Nov 79 08:49:37 GMT"},
        {"yy-80", u"Sun, 06 Nov 80 08:49:37 GMT"}, {"asctime", u"Sun Nov  6 08:49:37 1994"},
        {"lower", u"sun, 06 nov 1994 08:49:37 gmt"}, {"wrong-dow", u"Mon, 06 Nov 1994 08:49:37 GMT"},
        {"no-gmt", u"Sun, 06 Nov 1994 08:49:37"}, {"utc", u"Sun, 06 Nov 1994 08:49:37 UTC"},
        {"plus-zone", u"Sun, 06 Nov 1994 08:49:37 +0200"}, {"two-digit-70", u"Thu, 01 Jan 70 00:00:00 GMT"},
        {"two-digit-49", u"Fri, 01 Jan 49 00:00:00 GMT"}, {"no-time", u"Sun, 06 Nov 1994"},
        {"feb-30", u"Sun, 30 Feb 1994 08:49:37 GMT"}, {"leading-space", u"   Sun, 06 Nov 1994 08:49:37 GMT"},
        {"year-1600", u"Sun, 06 Nov 1600 08:49:37 GMT"}, {"year-30828", u"Sun, 06 Nov 30828 08:49:37 GMT"},
        {"ms-fraction", u"Sun, 06 Nov 1994 08:49:37.123 GMT"}, {"day-0", u"Sun, 00 Nov 1994 08:49:37 GMT"},
        {"day-32", u"Sun, 32 Nov 1994 08:49:37 GMT"}, {"hour-25", u"Sun, 06 Nov 1994 25:49:37 GMT"},
        {"hour-24", u"Sun, 06 Nov 1994 24:00:00 GMT"}, {"minute-60", u"Sun, 06 Nov 1994 08:60:37 GMT"},
        {"second-60", u"Sun, 06 Nov 1994 08:49:60 GMT"}, {"no-seconds", u"Sun, 06 Nov 1994 08:49 GMT"},
        {"no-time-zone", u"Sun, 06 Nov 1994 GMT"}, {"pm", u"Sun, 06 Nov 1994 08:49:37 PM GMT"},
    };
    for (const auto& [label, text] : to) {
        SCOPED_TRACE(label);
        wstr(0x10400, text);
        for (unsigned i = 0; i < 8; ++i) (void)memory.write_u16(0x10100 + 2 * i, 0x7777);
        set_last_error(0xdead);
        const u64 ok = call("WinHttpTimeToSystemTime", {0x10400, 0x10100});
        const std::string& windows = to_lines.at(label);
        EXPECT_EQ(std::to_string(ok) + " " + std::to_string(get_last_error()),
                  windows.substr(0, windows.find(' ', windows.find(' ') + 1)));
        if (ok) {
            u16 st[8];
            for (unsigned i = 0; i < 8; ++i) st[i] = memory.read_u16(0x10100 + 2 * i).value();
            char line[96];
            std::snprintf(line, sizeof(line), "%u-%u-%u dow=%u %u:%u:%u.%u", st[0], st[1], st[3], st[2], st[4], st[5],
                          st[6], st[7]);
            EXPECT_EQ(windows.substr(windows.find(' ', windows.find(' ') + 1) + 1), line);
        }
    }
    EXPECT_EQ(call("WinHttpTimeToSystemTime", {0, 0x10100}), 0u);
    EXPECT_EQ(get_last_error(), 87u);  // "to null-text 0 87"
    EXPECT_EQ(call("WinHttpTimeToSystemTime", {0x10400, 0}), 0u);
    EXPECT_EQ(get_last_error(), 87u);  // "to null-time 0 87"
}

TEST_P(WinHttpAuthTest, WebSocketCloseStatusAndComEntryPointsMatchWindows) {
    const u32 request = open_request();
    (void)memory.write_u16(0x10100, 0x7777);
    (void)memory.write_u32(0x10104, 0x7777);
    // "ws-close-status-null-after-open 6", "-session 12018", "-request 12018"
    // (before any parameter check), outputs untouched.
    EXPECT_EQ(call("WinHttpWebSocketQueryCloseStatus", {0, 0x10100, 0x10200, 8, 0x10104}), 6u);
    EXPECT_EQ(call("WinHttpWebSocketQueryCloseStatus", {session_, 0x10100, 0x10200, 8, 0x10104}), 12018u);
    EXPECT_EQ(call("WinHttpWebSocketQueryCloseStatus", {request, 0x10100, 0x10200, 124, 0x10104}), 12018u);
    EXPECT_EQ(call("WinHttpWebSocketQueryCloseStatus", {request, 0, 0x10200, 8, 0x10104}), 12018u);
    EXPECT_EQ(memory.read_u16(0x10100).value(), 0x7777u);
    EXPECT_EQ(memory.read_u32(0x10104).value(), 0x7777u);
    // "dll-can-unload-now 0x1", "dll-get-class-object-random 0x80040111 object=set".
    EXPECT_EQ(call("DllCanUnloadNow", {}), 1u);
    if (wide()) (void)memory.write_u64(0x10300, 0x7777); else (void)memory.write_u32(0x10300, 0x7777);
    EXPECT_EQ(static_cast<u32>(call("DllGetClassObject", {0x10400, 0x10500, 0x10300})), 0x80040111u);
    EXPECT_EQ(memory.read_u32(0x10300).value(), 0x7777u);
}

TEST_P(WinHttpAuthTest, EveryRealExportIsRegisteredWithItsOrdinal) {
    // tests/oracle_data/winhttp_exports.{x64,x86}.txt: "ordinal name" of the
    // Windows 11 DLL. The table carries the x64 ordinals (x86 swaps 42/43).
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/winhttp_exports.x64.txt");
    std::set<std::string> names;
    for (std::string line; std::getline(in, line);) {
        std::istringstream words(line);
        unsigned ordinal = 0;
        std::string name;
        words >> ordinal >> name;
        names.insert(name);
        auto* entry = find_export(exports, name);
        ASSERT_NE(entry, nullptr) << name;
        EXPECT_EQ(entry->ordinal, ordinal) << name;
    }
    EXPECT_EQ(names.size(), 92u);
    for (const auto& entry : exports.entries) EXPECT_TRUE(names.contains(entry.name)) << entry.name;
}

INSTANTIATE_TEST_SUITE_P(Bitness, WinHttpAuthTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });
