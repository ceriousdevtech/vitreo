// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_wtsapi32_sessions.cpp
/// @brief WTSEnumerateSessionsW, WTSLogoffSession / WTSDisconnectSession,
///        WTSSendMessageW, NetWkstaGetInfo and SetupDiDeleteDeviceInfo
///        replayed against Windows (tools/oracle_probe/
///        wine_staples_security_probe.c wts_ / wksta_ / sdi_ rows,
///        tests/oracle_data/wine_staples_security_probe{32,64}.expected).
///
/// The oracle has more sessions than Vitreo's one console session (Services,
/// an RDP listener and a disconnected RDP session), so the session list is
/// checked for the console entry and the struct layout only.

#include "../guest_export_api.hpp"

#include <winapi/advapi32/security/security.hpp>
#include <winapi/common/elevation.hpp>
#include <winapi/kernel32/environment/environment.hpp>
#include <winapi/kernel32/memory/global_local.hpp>
#include <winapi/networking/wkscli/wkscli.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/system/ntdll/heap/heap.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/system/ntdll/vm/memory.hpp>
#include <winapi/system/setupapi/setupapi.hpp>
#include <winapi/system/wtsapi32/wtsapi32.hpp>

#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::test;

namespace {

std::vector<std::string> lines(bool is64) {
    return oracle_lines(std::string("wine_staples_security_probe") + (is64 ? "64" : "32") + ".expected");
}

struct WtsFixture {
    explicit WtsFixture(bool is64, SessionMessagePresenter presenter = {}) : api(is64) {
        allocations.set_guest_64bit(is64);
        api.use(create_wtsapi32_thunks(allocations, environment, std::move(presenter)));
    }
    GuestExportApi api;
    VirtualMemoryManager vmm{api.memory()};
    HandleTable handles;
    HeapManager heap{vmm, api.memory(), handles};
    GlobalLocalManager allocations{heap};
    EnvironmentManager environment{"test.exe", api.memory()};
};

void wts_replay(bool is64) {
    WtsFixture f(is64);
    auto& api = f.api;
    const auto want = lines(is64);
    const GuestAddr info = api.alloc(8, 8), count = api.alloc(4, 4);
    // The list: one entry, the active console session, last error 0.
    api.wptr(info, 0x77); api.w32(count, 0x77);
    set_last_error(0xdead);
    ASSERT_EQ(api.call("WTSEnumerateSessionsW", {0, 0, 1, info, count}), 1u);
    EXPECT_EQ(get_last_error(), 0u);
    EXPECT_EQ(api.u32_at(count), 1u);
    const u64 list = api.ptr_at(info);
    ASSERT_NE(list, 0u);
    EXPECT_EQ(api.u32_at(list), 1u);                                         // SessionId
    EXPECT_EQ(api.wstring_at(api.ptr_at(list + api.ps())), "Console");       // pWinStationName
    EXPECT_EQ(api.u32_at(list + 2 * api.ps()), 0u);                          // WTSActive
    // sizeof(WTS_SESSION_INFOW) as the probe printed it.
    EXPECT_EQ(oracle_row(want, "wts_enum"), std::string("wts_enum\t1\t0\tcount>0\t") + (is64 ? "24" : "12"));
    EXPECT_NE(oracle_row(want, "wts_session\tother\tid>0\tConsole\t1").size(), 0u);
    (void)api.call("WTSFreeMemory", {list});
    EXPECT_EQ(f.allocations.global_size(list), 0u);

    struct Case { const char* n; u32 r, v; bool null_info, null_count; };
    const Case cases[] = {
        {"wts_enum_reserved1", 1, 1, false, false},
        {"wts_enum_version0", 0, 0, false, false},
        {"wts_enum_version2", 0, 2, false, false},
        {"wts_enum_null_info", 0, 1, true, false},
        {"wts_enum_null_count", 0, 1, false, true},
    };
    for (const auto& c : cases) {
        api.wptr(info, 0x77); api.w32(count, 0x77);
        set_last_error(0xdead);
        const u64 ok = api.call("WTSEnumerateSessionsW",
                                {0, c.r, c.v, c.null_info ? 0 : info, c.null_count ? 0 : count});
        const u64 p = api.ptr_at(info);
        const u32 n = api.u32_at(count);
        const std::string line = std::string(c.n) + "\t" + hexs(ok) + "\t" + hexs(get_last_error()) + "\t" +
                                 (c.null_info || p == 0x77 ? "info-untouched" : p ? "info-set" : "info-null") + "\t" +
                                 (c.null_count || n == 0x77 ? "count-untouched" : n ? "count>0" : "count=0");
        EXPECT_EQ(line, oracle_row(want, c.n));
    }
    const u32 missing = 0x7777;
    struct End { const char* n; const char* api; u32 wait; };
    for (const End e : {End{"wts_logoff_missing", "WTSLogoffSession", 0},
                        End{"wts_logoff_missing_wait", "WTSLogoffSession", 1},
                        End{"wts_disconnect_missing", "WTSDisconnectSession", 0},
                        End{"wts_disconnect_missing_wait", "WTSDisconnectSession", 1}}) {
        set_last_error(0xdead);
        const u64 ok = api.call(e.api, {0, missing, e.wait});
        EXPECT_EQ(std::string(e.n) + "\t" + hexs(ok) + "\t" + hexs(get_last_error()), oracle_row(want, e.n));
    }
    const GuestAddr title = api.put_wstring(u"Vitreo probe");
    const GuestAddr text = api.put_wstring(u"WTSSendMessage probe (closes itself)");
    const GuestAddr resp = api.alloc(4, 4);
    for (const auto& [name, wait] : {std::pair{"wts_send_missing", 1u}, std::pair{"wts_send_missing_nowait", 0u}}) {
        api.w32(resp, 0xdead);
        set_last_error(0xdead);
        const u64 ok = api.call("WTSSendMessageW", {0, missing, title, 24, text, 72, 0, 1, resp, wait});
        EXPECT_EQ(std::string(name) + "\t" + hexs(ok) + "\t" + hexs(get_last_error()) + "\t" + hexs(api.u32_at(resp)),
                  oracle_row(want, name));
    }
    // The console session itself is neither logged off nor disconnected by
    // a guest: those fail loudly.
    set_last_error(0);
    EXPECT_EQ(api.call("WTSLogoffSession", {0, 0xFFFFFFFFu, 0}), 0u);
    EXPECT_EQ(get_last_error(), error_codes::ERROR_NOT_SUPPORTED);
    set_last_error(0);
    EXPECT_EQ(api.call("WTSDisconnectSession", {0, 1, 1}), 0u);
    EXPECT_EQ(get_last_error(), error_codes::ERROR_NOT_SUPPORTED);
}

}  // namespace

TEST(Wtsapi32SessionsOracle, MatchesWindowsX64) { wts_replay(true); }
TEST(Wtsapi32SessionsOracle, MatchesWindowsX86) { wts_replay(false); }

// Learn WTSSendMessage: the box goes to the session's desktop with the
// caller's title, text (byte-counted), style and timeout; bWait TRUE returns
// the button, FALSE returns at once with IDASYNC.
TEST(Wtsapi32SessionsOracle, SendMessageShowsTheBoxOnTheConsole) {
    struct Seen { std::string title, text; u32 style{0}, timeout{0}; int calls{0}; };
    auto seen = std::make_shared<Seen>();
    WtsFixture f(true, [seen](const std::string& title, const std::string& text, u32 style, u32 timeout) {
        seen->title = title; seen->text = text; seen->style = style; seen->timeout = timeout; ++seen->calls;
        return 6;  // IDYES
    });
    auto& api = f.api;
    const GuestAddr title = api.put_wstring(u"Title!!");
    const GuestAddr text = api.put_wstring(u"Body text");
    const GuestAddr resp = api.alloc(4, 4);
    api.w32(resp, 0xdead);
    // TitleLength 10 bytes: five characters of "Title!!".
    ASSERT_EQ(api.call("WTSSendMessageW", {0, 0xFFFFFFFFu, title, 10, text, 18, 4, 30, resp, 1}), 1u);
    EXPECT_EQ(api.u32_at(resp), 6u);
    EXPECT_EQ(seen->title, "Title");
    EXPECT_EQ(seen->text, "Body text");
    EXPECT_EQ(seen->style, 4u);
    EXPECT_EQ(seen->timeout, 30u);
    api.w32(resp, 0xdead);
    ASSERT_EQ(api.call("WTSSendMessageW", {0, 1, title, 14, text, 18, 0, 0, resp, 0}), 1u);
    EXPECT_EQ(api.u32_at(resp), 32001u);  // IDASYNC
}

namespace {

void wksta_replay(bool is64) {
    GuestExportApi api(is64);
    VirtualMemoryManager vmm{api.memory()};
    HandleTable handles;
    HeapManager heap{vmm, api.memory(), handles};
    static const GuestElevationState elevated(true);  // the oracle's elevated administrator
    SecurityStubs security{handles, nullptr, &elevated};
    WksCliManager mgr;
    mgr.set_heap_manager(&heap);
    mgr.set_security(&security);
    mgr.set_computer_name_provider([] { return std::string("VITREO-TEST"); });
    api.use(create_wkscli_thunks(mgr));
    const auto want = lines(is64);
    const GuestAddr buf = api.alloc(8, 8);
    const u32 ps = api.ps();
    // The capsule account is an administrator as the oracle's is, so the
    // administrator-only levels answer too.
    bool admin = false;
    {
        bool impersonating = false;
        std::vector<u8> ba{1, 2, 0, 0, 0, 0, 0, 5, 32, 0, 0, 0, 0x20, 2, 0, 0};
        for (const auto& g : security.effective_identity(impersonating).groups)
            if (g.sid == ba && (g.attributes & 0x4) && !(g.attributes & 0x10)) admin = true;
    }
    for (const u32 level : {100u, 101u, 102u, 0u, 1u, 99u, 103u, 502u, 1013u}) {
        if (!admin && (level == 102 || level == 502)) continue;
        api.wptr(buf, 0x77);
        set_last_error(0xdead);
        const u64 st = api.call("NetWkstaGetInfo", {0, level, buf});
        const u64 p = api.ptr_at(buf);
        std::string line = "wksta_level" + std::to_string(level) + "\t" + hexs(st) + "\t" + hexs(get_last_error()) +
                           "\t" + (p == 0x77 ? "buf-untouched" : p ? "buf-set" : "buf-null");
        if (st == 0 && p && level == 502) {
            for (u32 k = 0; k < 35; ++k) line += "\t" + hexs(api.u32_at(p + 4 * k));
        } else if (st == 0 && p) {
            line += "\t" + std::to_string(api.u32_at(p));
            line += std::string("\t") + (api.wstring_at(api.ptr_at(p + ps)) == "VITREO-TEST" ? "name=computer" : "name-differs");
            line += "\t" + api.wstring_at(api.ptr_at(p + 2 * ps));
            line += "\t" + std::to_string(api.u32_at(p + 3 * ps)) + "." + std::to_string(api.u32_at(p + 3 * ps + 4));
            if (level >= 101) line += "\t" + api.wstring_at(api.ptr_at(p + 3 * ps + 8));
            if (level == 102) line += std::string("\t") + (api.u32_at(p + 4 * ps + 8) ? "users>0" : "users=0");
            line += "\tsize>0";
        }
        EXPECT_EQ(line, oracle_row(want, "wksta_level" + std::to_string(level)));
    }
    const GuestAddr empty = api.put_wstring(u"");
    const GuestAddr self = api.put_wstring(u"\\\\vitreo-test");
    for (const auto& [name, server] : {std::pair{"wksta_empty_server", empty}, std::pair{"wksta_self_server", self}}) {
        set_last_error(0xdead);
        const u64 st = api.call("NetWkstaGetInfo", {server, 100, buf});
        EXPECT_EQ(std::string(name) + "\t" + hexs(st) + "\t" + hexs(get_last_error()), oracle_row(want, name));
    }
}

}  // namespace

TEST(NetWkstaGetInfoOracle, MatchesWindowsX64) { wksta_replay(true); }
TEST(NetWkstaGetInfoOracle, MatchesWindowsX86) { wksta_replay(false); }

namespace {

void sdi_replay(bool is64) {
    GuestExportApi api(is64);
    // The oracle ran as an elevated administrator (device creation needs it).
    static const GuestElevationState elevated(true);
    api.use(create_setupapi_thunks([] { return std::string{"Test Apple GPU"}; }, nullptr, nullptr, &elevated));
    const auto want = lines(is64);
    const u32 cb = is64 ? 32 : 28;  // sizeof(SP_DEVINFO_DATA)
    const GuestAddr system_class = api.put(std::vector<u8>{0x7d, 0xe9, 0x36, 0x4d, 0x25, 0xe3, 0xce, 0x11,
                                                           0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18});
    auto data = [&] { const GuestAddr d = api.alloc(cb, 8); api.w32(d, cb); return d; };
    const u64 set = api.call("SetupDiCreateDeviceInfoList", {system_class, 0});
    const u64 other = api.call("SetupDiCreateDeviceInfoList", {system_class, 0});
    const GuestAddr a = data(), b = data(), c = data(), foreign = data();
    const u64 ok1 = api.call("SetupDiCreateDeviceInfoW", {set, api.put_wstring(u"VitreoProbeA"), system_class, 0, 0, 1, a});
    const u64 ok2 = api.call("SetupDiCreateDeviceInfoW", {set, api.put_wstring(u"VitreoProbeB"), system_class, 0, 0, 1, b});
    const u64 ok3 = api.call("SetupDiCreateDeviceInfoW", {other, api.put_wstring(u"VitreoProbeC"), system_class, 0, 0, 1, foreign});
    EXPECT_EQ("sdi_create\t" + hexs(ok1) + "\t" + hexs(ok2) + "\t" + hexs(ok3), oracle_row(want, "sdi_create"));
    auto del = [&](const char* name, u64 s, GuestAddr d) {
        set_last_error(0xdead);
        const u64 ok = api.call("SetupDiDeleteDeviceInfo", {s, d});
        EXPECT_EQ(std::string(name) + "\t" + hexs(ok) + "\t" + hexs(get_last_error()), oracle_row(want, name));
    };
    auto enumerate = [&](const char* name, u32 index, const char* tail) {
        set_last_error(0xdead);
        const u64 ok = api.call("SetupDiEnumDeviceInfo", {set, index, c});
        std::string line = std::string(name) + "\t" + hexs(ok) + "\t" + hexs(get_last_error());
        if (tail) line += std::string("\t") + (ok && api.ptr_at(c + 24) == api.ptr_at(b + 24) ? "is-second" : "not-second");
        EXPECT_EQ(line, oracle_row(want, name));
    };
    del("sdi_delete_first", set, a);
    enumerate("sdi_enum0_after", 0, "x");
    enumerate("sdi_enum1_after", 1, nullptr);
    del("sdi_delete_again", set, a);
    del("sdi_delete_null", set, 0);
    const GuestAddr badcb = data();
    for (u32 i = 0; i < cb; i += 4) api.w32(badcb + i, api.u32_at(b + i));
    api.w32(badcb, 4);
    del("sdi_delete_badcb", set, badcb);
    del("sdi_delete_foreign", set, foreign);
    del("sdi_delete_badset", 0x1234, b);
    del("sdi_delete_invalidset", is64 ? ~0ull : 0xFFFFFFFFull, b);
    del("sdi_delete_second", set, b);
    enumerate("sdi_enum0_empty", 0, nullptr);
    (void)api.call("SetupDiDestroyDeviceInfoList", {set});
    (void)api.call("SetupDiDestroyDeviceInfoList", {other});
}

}  // namespace

TEST(SetupDiDeleteDeviceInfoOracle, MatchesWindowsX64) { sdi_replay(true); }
TEST(SetupDiDeleteDeviceInfoOracle, MatchesWindowsX86) { sdi_replay(false); }
