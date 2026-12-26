/// @file winsta.cpp
/// @brief winsta.dll WinStation* exports over Vitreo's console session.
///
/// Contract sources. Learn documents only WinStationQueryInformationW
/// (archived "WinStationQueryInformationW function": hServer
/// SERVERNAME_CURRENT, LogonId LOGONID_CURRENT, class WinStationInformation,
/// a WINSTATIONINFORMATIONW of exactly its size; BOOLEAN result with
/// GetLastError) and winternl.h declares that structure (1216 bytes,
/// LogonId after 70 reserved bytes). Every other export, every field of
/// WINSTATIONINFORMATIONW and every error below was measured on Windows 11
/// with tools/oracle_probe/winsta_contract_probe.c, x86 = x64, in an
/// interactive session (winsta_contract_probe{,.x86}.expected) and in the
/// services session (.session0.*).
///
/// Vitreo runs every guest of a capsule in one interactive console session,
/// the one WTSEnumerateSessions / ProcessIdToSessionId report: id 1, named
/// "Console", WTSActive. Session-changing requests aimed at it (disconnect,
/// reset, connect-to-self, shadow) fail as Windows fails them or, where
/// Windows would act (disconnect / reset the console), fail loudly: the
/// console is the Mac user's own login.

#include "platform/host_computer_name.hpp"
#include "platform/host_user_name.hpp"
#include "winsta.hpp"

#include "vitreo/filetime.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace vitreo::winapi::inline winsta {
namespace {

constexpr u32 LOGONID_CURRENT = 0xFFFFFFFFu;
constexpr u32 kSessionId = 1;            // the console session
constexpr u32 kStateActive = 0;          // WTSActive
constexpr u32 kWinStationInformation = 8;
constexpr u32 kWinStationInformationSize = 1216;   // sizeof(WINSTATIONINFORMATIONW)
constexpr usize kWinStationNameChars = 33;         // WINSTATIONNAME_LENGTH + 1
constexpr u32 kGPTR = 0x0040;

// winerror.h
constexpr u32 kErrorNoToken = 1008;
constexpr u32 kErrorCtxWinStationNotFound = 7022;
constexpr u32 kErrorCtxWinStationAccessDenied = 7045;
constexpr u32 kErrorCtxShadowInvalid = 7050;

// WINSTATIONINFORMATIONW, measured (qiW8 dumps): ConnectState @0,
// WinStationName[33] @4, LogonId @72, ConnectTime @80, DisconnectTime @88,
// LastInputTime @96, LogonTime @104, the protocol status counters
// 112..1123, Domain[18] @0x464, UserName[21] @0x488, CurrentTime @0x4B8.
constexpr usize kInfoState = 0;
constexpr usize kInfoName = 4;
constexpr usize kInfoLogonId = 72;
constexpr usize kInfoDomain = 0x464;
constexpr usize kInfoDomainChars = 18;
constexpr usize kInfoUser = 0x488;
constexpr usize kInfoUserChars = 21;
constexpr usize kInfoCurrentTime = 0x4B8;

struct WinstaCtx {
    GlobalLocalManager& allocations;
    const EnvironmentManager& environment;
    WinstaHost host;
    std::mutex mutex;
    /// Server handles from WinStationOpenServerW: true = this machine.
    std::set<u64> local_servers;
    std::set<u64> remote_servers;
    u64 next_server = 0x7E570004;
};

std::string env_or(const EnvironmentManager& env, std::string_view name, std::string_view fallback) {
    const auto value = env.get_variable(name);
    return value.is_ok() ? value.value() : std::string(fallback);
}
std::string user_name(const WinstaCtx& c) { return env_or(c.environment, "USERNAME", platform::host_user_name()); }
std::string domain_name(const WinstaCtx& c) {
    return env_or(c.environment, "USERDOMAIN",
                  env_or(c.environment, "COMPUTERNAME", platform::host_computer_name().netbios));
}

void put_le(std::vector<Byte>& b, usize at, u64 v, usize n) {
    for (usize i = 0; i < n; ++i) b[at + i] = static_cast<Byte>((v >> (8 * i)) & 0xFF);
}
void put_text(std::vector<Byte>& b, usize at, usize capacity, std::string_view text, bool wide) {
    if (wide) {
        const std::vector<u16> units = utf8_to_utf16(text);
        const usize n = std::min(units.size(), capacity - 1);
        for (usize i = 0; i < n; ++i) put_le(b, at + i * 2, units[i], 2);
    } else {
        const usize n = std::min(text.size(), capacity - 1);
        for (usize i = 0; i < n; ++i) b[at + i] = static_cast<Byte>(text[i]);
    }
}

void fail(Marshaler& m, u32 error) {
    set_last_error(error);
    m.set_return(0);
}

void unimplemented_once(const char* what) {
    static std::mutex mutex;
    static std::set<std::string> seen;
    std::lock_guard lock(mutex);
    if (seen.insert(what).second) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED winsta!%s\n", what);
}

/// hServer: NULL (SERVERNAME_CURRENT) or a handle WinStationOpenServerW
/// returned for this machine. A handle for a name that is no server here is
/// ERROR_INVALID_HANDLE on use (measured: ping bogus gle=6); so is a value
/// that was never returned.
bool check_server(Marshaler& m, WinstaCtx& c, u64 server) {
    if (server == 0) return true;
    std::lock_guard lock(c.mutex);
    if (c.local_servers.count(server) != 0) return true;
    fail(m, error_codes::ERROR_INVALID_HANDLE);
    return false;
}

/// The session a LogonId names: LOGONID_CURRENT is the caller's own.
bool is_console(u32 logon_id) { return logon_id == LOGONID_CURRENT || logon_id == kSessionId; }

// HANDLE WinStationOpenServerW(PCWSTR ServerName). Measured: any name gets a
// handle with last error 0 (NULL, and a name that resolves to nothing).
void winsta_WinStationOpenServerW(WinstaCtx& c, Marshaler& m) {
    const GuestAddr name_ptr = m.arg_ptr(0);
    std::string name;
    if (name_ptr != 0) {
        if (auto r = m.read_wide_string(name_ptr); r.is_ok()) name = r.value();
    }
    std::string upper = name;
    while (upper.size() >= 2 && upper[0] == '\\' && upper[1] == '\\') upper.erase(0, 2);
    std::transform(upper.begin(), upper.end(), upper.begin(),
                   [](char ch) { return static_cast<char>(std::toupper(static_cast<unsigned char>(ch))); });
    std::string computer =
        env_or(c.environment, "COMPUTERNAME", platform::host_computer_name().netbios);
    std::transform(computer.begin(), computer.end(), computer.begin(),
                   [](char ch) { return static_cast<char>(std::toupper(static_cast<unsigned char>(ch))); });
    const bool local = upper.empty() || upper == "." || upper == "LOCALHOST" || upper == computer ||
                       upper == "127.0.0.1";
    std::lock_guard lock(c.mutex);
    const u64 handle = c.next_server;
    c.next_server += 4;
    (local ? c.local_servers : c.remote_servers).insert(handle);
    set_last_error(0);
    m.set_return(handle);
}

// BOOLEAN WinStationCloseServer(HANDLE). Measured: TRUE for NULL and for an
// open handle, last error untouched.
void winsta_WinStationCloseServer(WinstaCtx& c, Marshaler& m) {
    const u64 server = m.arg(0);
    std::lock_guard lock(c.mutex);
    c.local_servers.erase(server);
    c.remote_servers.erase(server);
    m.set_return(1);
}

// BOOLEAN WinStationServerPing(HANDLE). Measured: NULL is TRUE with the last
// error untouched; a handle naming no server is ERROR_INVALID_HANDLE.
void winsta_WinStationServerPing(WinstaCtx& c, Marshaler& m) {
    if (!check_server(m, c, m.arg(0))) return;
    m.set_return(1);
}

// BOOLEAN WinStationEnumerate{W,A}(HANDLE, PSESSIONID* ppSessionIds,
// PULONG pCount). SESSIONIDW = {ULONG SessionId; WCHAR WinStationName[33];
// WINSTATIONSTATECLASS State} = 76 bytes, SESSIONIDA 44 (State at 72 / 40);
// measured on both bitnesses. TRUE with last error 0; the array is freed with
// WinStationFreeMemory. Vitreo's one session is {1, "Console", Active}.
void enumerate(WinstaCtx& c, Marshaler& m, bool wide) {
    if (!check_server(m, c, m.arg(0))) return;
    const GuestAddr list_out = m.arg_ptr(1);
    const GuestAddr count_out = m.arg_ptr(2);
    const usize entry = wide ? 76 : 44;
    const usize state_at = wide ? 72 : 40;
    std::vector<Byte> block(entry, 0);
    put_le(block, 0, kSessionId, 4);
    put_text(block, 4, kWinStationNameChars, "Console", wide);
    put_le(block, state_at, kStateActive, 4);
    const u64 allocation = c.allocations.global_alloc(kGPTR, block.size(), /*local=*/true);
    if (allocation == 0) {
        fail(m, error_codes::ERROR_NOT_ENOUGH_MEMORY);
        return;
    }
    if (m.memory().write_bytes(allocation, block.data(), block.size()).is_err() ||
        m.write_ptr(list_out, allocation).is_err() || m.write_u32(count_out, 1).is_err()) {
        (void)c.allocations.global_free(allocation);
        fail(m, error_codes::ERROR_NOACCESS);
        return;
    }
    set_last_error(0);
    m.set_return(1);
}
void winsta_WinStationEnumerateW(WinstaCtx& c, Marshaler& m) { enumerate(c, m, true); }
void winsta_WinStationEnumerateA(WinstaCtx& c, Marshaler& m) { enumerate(c, m, false); }

// BOOLEAN WinStationFreeMemory(PVOID). Measured: TRUE, last error untouched,
// NULL included.
void winsta_WinStationFreeMemory(WinstaCtx& c, Marshaler& m) {
    const GuestAddr block = m.arg_ptr(0);
    if (block != 0) (void)c.allocations.global_free(block);
    m.set_return(1);
}

// BOOLEAN WinStationQueryInformationW(HANDLE hServer, ULONG LogonId,
// WINSTATIONINFOCLASS, PVOID, ULONG Length, PULONG ReturnLength).
// Measured for WinStationInformation (8):
//  * NULL ReturnLength, or NULL buffer: ERROR_INVALID_PARAMETER, nothing
//    written;
//  * a session that does not exist: ERROR_FILE_NOT_FOUND;
//  * Length below 1216: ERROR_INVALID_PARAMETER with *ReturnLength = 0;
//  * otherwise TRUE, *ReturnLength = 1216, last error ERROR_NO_TOKEN for the
//    caller's own session (LOGONID_CURRENT or its id).
// Classes Windows does not serve fail ERROR_INVALID_FUNCTION (0, 5, 9-13,
// 15-19, 21-24, 26, 27, 30-38 but 37); 14 and 37 ERROR_ACCESS_DENIED; 29
// ERROR_INVALID_PARAMETER. The classes Windows serves besides 8 (1-4, 6, 7,
// 20, 25, 28, 39, 40) are not modelled and fail loudly.
void winsta_WinStationQueryInformationW(WinstaCtx& c, Marshaler& m) {
    if (!check_server(m, c, m.arg(0))) return;
    const u32 logon_id = m.arg32(1);
    const u32 info_class = m.arg32(2);
    const GuestAddr buffer = m.arg_ptr(3);
    const u32 length = m.arg32(4);
    const GuestAddr return_length = m.arg_ptr(5);
    if (info_class != kWinStationInformation) {
        switch (info_class) {
        case 1: case 2: case 3: case 4: case 6: case 7: case 20: case 25: case 28: case 39: case 40: {
            const std::string what = "WinStationQueryInformationW: WINSTATIONINFOCLASS " +
                                     std::to_string(info_class);
            unimplemented_once(what.c_str());
            fail(m, error_codes::ERROR_NOT_SUPPORTED);
            return;
        }
        case 14: case 37: fail(m, error_codes::ERROR_ACCESS_DENIED); return;
        case 29: fail(m, error_codes::ERROR_INVALID_PARAMETER); return;
        default: fail(m, error_codes::ERROR_INVALID_FUNCTION); return;
        }
    }
    if (return_length == 0 || buffer == 0) {
        fail(m, error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    if (!is_console(logon_id)) {
        fail(m, error_codes::ERROR_FILE_NOT_FOUND);
        return;
    }
    if (length < kWinStationInformationSize) {
        (void)m.write_u32(return_length, 0);
        fail(m, error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    std::vector<Byte> info(kWinStationInformationSize, 0);
    put_le(info, kInfoState, kStateActive, 4);
    put_text(info, kInfoName, kWinStationNameChars, "Console", true);
    put_le(info, kInfoLogonId, kSessionId, 4);
    put_text(info, kInfoDomain, kInfoDomainChars, domain_name(c), true);
    put_text(info, kInfoUser, kInfoUserChars, user_name(c), true);
    // The connect / disconnect / last-input / logon times and the protocol
    // counters stay zero: the console session has no RDP history, the same
    // policy as WTSQuerySessionInformation's WTSINFO here. CurrentTime is now.
    put_le(info, kInfoCurrentTime, filetime_now_system_clock(), 8);
    if (m.memory().write_bytes(buffer, info.data(), info.size()).is_err() ||
        m.write_u32(return_length, kWinStationInformationSize).is_err()) {
        fail(m, error_codes::ERROR_NOACCESS);
        return;
    }
    set_last_error(kErrorNoToken);
    m.set_return(1);
}

// The ANSI query, name lookups and their converse are not implemented by
// Windows 11 winsta.dll: each fails ERROR_INVALID_FUNCTION (measured qiA8,
// nameA, idA).
void winsta_ansi_not_served(Marshaler& m) { fail(m, error_codes::ERROR_INVALID_FUNCTION); }

// BOOLEAN WinStationNameFromLogonIdW(HANDLE, ULONG LogonId, PWSTR Name).
// Measured: TRUE with last error 0, the name and its NUL written (nothing
// after); a session that does not exist is ERROR_CTX_WINSTATION_NOT_FOUND.
void winsta_WinStationNameFromLogonIdW(WinstaCtx& c, Marshaler& m) {
    if (!check_server(m, c, m.arg(0))) return;
    const u32 logon_id = m.arg32(1);
    const GuestAddr name = m.arg_ptr(2);
    if (!is_console(logon_id)) {
        fail(m, kErrorCtxWinStationNotFound);
        return;
    }
    const std::u16string text = u"Console";
    for (usize i = 0; i <= text.size(); ++i) {
        if (m.write_u16(name + i * 2, i < text.size() ? static_cast<u16>(text[i]) : 0).is_err()) {
            fail(m, error_codes::ERROR_NOACCESS);
            return;
        }
    }
    set_last_error(0);
    m.set_return(1);
}

// BOOLEAN LogonIdFromWinStationNameW(HANDLE, PCWSTR Name, PULONG LogonId).
// Measured: the name matches case-insensitively, TRUE with last error 0; an
// unknown name is ERROR_CTX_WINSTATION_NOT_FOUND with *LogonId untouched.
void winsta_LogonIdFromWinStationNameW(WinstaCtx& c, Marshaler& m) {
    if (!check_server(m, c, m.arg(0))) return;
    const GuestAddr name_ptr = m.arg_ptr(1);
    const GuestAddr id_out = m.arg_ptr(2);
    std::string name;
    if (name_ptr != 0) {
        if (auto r = m.read_wide_string(name_ptr); r.is_ok()) name = r.value();
    }
    std::transform(name.begin(), name.end(), name.begin(),
                   [](char ch) { return static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); });
    if (name != "console") {
        fail(m, kErrorCtxWinStationNotFound);
        return;
    }
    if (m.write_u32(id_out, kSessionId).is_err()) {
        fail(m, error_codes::ERROR_NOACCESS);
        return;
    }
    set_last_error(0);
    m.set_return(1);
}

// BOOLEAN WinStationGetProcessSid(HANDLE, DWORD ProcessId,
// FILETIME ProcessStartTime, PVOID pProcessUserSid, PDWORD pdwSidSize).
// FILETIME is passed by value: two stack DWORDs on x86, one register on x64.
// Measured:
//  * a process ID that does not exist: ERROR_INVALID_PARAMETER;
//  * a start time other than the process's creation time (zero included):
//    ERROR_INVALID_HANDLE, *pdwSidSize untouched;
//  * the System process from a user session: ERROR_ACCESS_DENIED;
//  * a buffer smaller than the SID (NULL with size 0 included):
//    ERROR_INSUFFICIENT_BUFFER, *pdwSidSize = the SID length, buffer
//    untouched;
//  * success: the SID copied, *pdwSidSize = its length, last error
//    untouched.
void winsta_WinStationGetProcessSid(WinstaCtx& c, Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    if (!check_server(m, c, m.arg(0))) return;
    const u32 pid = m.arg32(1);
    u64 start_time = 0;
    usize next = 3;
    if (is64) {
        start_time = m.arg(2);
    } else {
        start_time = static_cast<u64>(m.arg32(2)) | (static_cast<u64>(m.arg32(3)) << 32);
        next = 4;
    }
    const GuestAddr sid_out = m.arg_ptr(next);
    const GuestAddr size_io = m.arg_ptr(next + 1);
    if (pid == 0 || pid == 4) {
        fail(m, error_codes::ERROR_ACCESS_DENIED);
        return;
    }
    std::optional<WinstaProcess> found;
    if (c.host.processes) {
        for (const WinstaProcess& p : c.host.processes()) {
            if (p.pid == pid) { found = p; break; }
        }
    }
    if (!found) {
        fail(m, error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    if (!found->start_time || *found->start_time != start_time) {
        fail(m, error_codes::ERROR_INVALID_HANDLE);
        return;
    }
    const std::vector<u8> sid = c.host.user_sid ? c.host.user_sid() : std::vector<u8>{};
    if (sid.empty()) {
        unimplemented_once("WinStationGetProcessSid: no user SID source");
        fail(m, error_codes::ERROR_NOT_SUPPORTED);
        return;
    }
    const auto size = m.read_u32(size_io);
    if (size.is_err()) {
        fail(m, error_codes::ERROR_NOACCESS);
        return;
    }
    if (sid_out == 0 || size.value() < sid.size()) {
        (void)m.write_u32(size_io, static_cast<u32>(sid.size()));
        fail(m, error_codes::ERROR_INSUFFICIENT_BUFFER);
        return;
    }
    if (m.memory().write_bytes(sid_out, sid.data(), sid.size()).is_err()) {
        fail(m, error_codes::ERROR_NOACCESS);
        return;
    }
    (void)m.write_u32(size_io, static_cast<u32>(sid.size()));
    m.set_return(1);
}

// BOOLEAN WinStationConnectW(HANDLE, ULONG LogonId, ULONG TargetLogonId,
// PCWSTR pPassword, BOOLEAN bWait): attach session LogonId to the terminal
// of TargetLogonId (LOGONID_CURRENT: the caller's). Measured: a session that
// does not exist is ERROR_FILE_NOT_FOUND; connecting the caller's own
// session to itself is ERROR_CTX_WINSTATION_ACCESS_DENIED. Vitreo has no
// other session, so those are every case.
void winsta_WinStationConnectW(WinstaCtx& c, Marshaler& m) {
    if (!check_server(m, c, m.arg(0))) return;
    const u32 logon_id = m.arg32(1);
    const u32 target = m.arg32(2);
    if (!is_console(logon_id) || !is_console(target)) {
        fail(m, error_codes::ERROR_FILE_NOT_FOUND);
        return;
    }
    fail(m, kErrorCtxWinStationAccessDenied);
}

// BOOLEAN WinStationShadow(HANDLE, PCWSTR TargetServer, ULONG TargetLogonId,
// UCHAR HotkeyVk, USHORT HotkeyModifiers). Measured: ERROR_CTX_SHADOW_INVALID
// for a session that does not exist and for the caller's own session.
void winsta_WinStationShadow(WinstaCtx& c, Marshaler& m) {
    if (!check_server(m, c, m.arg(0))) return;
    fail(m, kErrorCtxShadowInvalid);
}

// BOOLEAN WinStationDisconnect / WinStationReset(HANDLE, ULONG LogonId,
// BOOLEAN bWait). Measured: a session that does not exist is
// ERROR_FILE_NOT_FOUND. Disconnecting or resetting (logging off) the
// console session would end the Mac user's own session; that request fails
// loudly, as WTSDisconnectSession / WTSLogoffSession do here.
void end_session(WinstaCtx& c, Marshaler& m, const char* what) {
    if (!check_server(m, c, m.arg(0))) return;
    if (!is_console(m.arg32(1))) {
        fail(m, error_codes::ERROR_FILE_NOT_FOUND);
        return;
    }
    unimplemented_once(what);
    fail(m, error_codes::ERROR_NOT_SUPPORTED);
}
void winsta_WinStationDisconnect(WinstaCtx& c, Marshaler& m) {
    end_session(c, m, "WinStationDisconnect: disconnecting the console session");
}
void winsta_WinStationReset(WinstaCtx& c, Marshaler& m) {
    end_session(c, m, "WinStationReset: resetting the console session");
}

constexpr ExportRow<WinstaCtx> kWinstaExports[] = {
    row<WinstaCtx, winsta_WinStationOpenServerW>("WinStationOpenServerW", 0, 4),
    row<WinstaCtx, winsta_WinStationCloseServer>("WinStationCloseServer", 0, 4),
    row<WinstaCtx, winsta_WinStationServerPing>("WinStationServerPing", 0, 4),
    row<WinstaCtx, winsta_WinStationEnumerateW>("WinStationEnumerateW", 0, 12),
    row<WinstaCtx, winsta_WinStationEnumerateA>("WinStationEnumerateA", 0, 12),
    row<WinstaCtx, winsta_WinStationFreeMemory>("WinStationFreeMemory", 0, 4),
    row<WinstaCtx, winsta_WinStationQueryInformationW>("WinStationQueryInformationW", 0, 24),
    row<WinstaCtx, winsta_WinStationNameFromLogonIdW>("WinStationNameFromLogonIdW", 0, 12),
    row<WinstaCtx, winsta_LogonIdFromWinStationNameW>("LogonIdFromWinStationNameW", 0, 12),
    row<WinstaCtx, winsta_WinStationGetProcessSid>("WinStationGetProcessSid", 0, 24),
    row<WinstaCtx, winsta_WinStationConnectW>("WinStationConnectW", 0, 20),
    row<WinstaCtx, winsta_WinStationShadow>("WinStationShadow", 0, 20),
    row<WinstaCtx, winsta_WinStationDisconnect>("WinStationDisconnect", 0, 12),
    row<WinstaCtx, winsta_WinStationReset>("WinStationReset", 0, 12),
};

} // namespace

DllExports create_winsta_thunks(GlobalLocalManager& allocations,
                                const EnvironmentManager& environment,
                                WinstaHost host) {
    DllExports exports;
    auto ctx = std::shared_ptr<WinstaCtx>(
        new WinstaCtx{allocations, environment, std::move(host), {}, {}, {}, 0x7E570004});
    append_rows(exports, kWinstaExports, ctx);
    // The ANSI query and name lookups: exported by winsta.dll, refused there.
    exports.entries.push_back({"WinStationQueryInformationA", 0, winsta_ansi_not_served, 24});
    exports.entries.push_back({"WinStationNameFromLogonIdA", 0, winsta_ansi_not_served, 12});
    exports.entries.push_back({"LogonIdFromWinStationNameA", 0, winsta_ansi_not_served, 12});
    return exports;
}

} // namespace vitreo::winapi::winsta
