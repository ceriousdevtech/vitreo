/// @file wtsapi32.cpp
/// @brief Remote Desktop Services session-information contracts.

#include "platform/host_computer_name.hpp"
#include "platform/host_user_name.hpp"
#include "wtsapi32.hpp"
#include "vitreo/filetime.hpp"

#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace vitreo::winapi::inline wtsapi32 {
namespace {

constexpr u64 WTS_CURRENT_SERVER_HANDLE = 0;
constexpr u32 WTS_CURRENT_SESSION = 0xFFFFFFFFu;
constexpr u32 VITREO_SESSION_ID = 1;
constexpr u32 WTS_ACTIVE = 0;
constexpr u32 WTS_SESSIONSTATE_UNLOCK = 1;
constexpr usize WINSTATION_NAME_CAPACITY = 33;
constexpr usize USER_NAME_CAPACITY = 21;
constexpr usize DOMAIN_NAME_CAPACITY = 18;

enum class WtsInfoClass : u32 {
    InitialProgram = 0,
    ApplicationName = 1,
    WorkingDirectory = 2,
    SessionId = 4,
    UserName = 5,
    WinStationName = 6,
    DomainName = 7,
    ConnectState = 8,
    ClientName = 10,
    ClientDirectory = 11,
    ClientHardwareId = 13,
    ClientProtocolType = 16,
    SessionInfo = 24,
    SessionInfoEx = 25,
    IsRemoteSession = 29,
};

std::string environment_or(
    const EnvironmentManager& environment,
    std::string_view name,
    std::string_view fallback
) {
    const auto value = environment.get_variable(name);
    return value.is_ok() ? value.value() : std::string(fallback);
}

std::vector<Byte> scalar_payload(u64 value, usize size) {
    std::vector<Byte> bytes(size);
    for (usize index = 0; index < size; ++index) {
        bytes[index] = static_cast<Byte>((value >> (index * 8)) & 0xFFu);
    }
    return bytes;
}

std::vector<Byte> string_payload(std::string_view value, bool wide) {
    if (!wide) {
        std::vector<Byte> bytes(value.size() + 1);
        std::memcpy(bytes.data(), value.data(), value.size());
        return bytes;
    }

    const std::vector<u16> utf16 = utf8_to_utf16(value);
    std::vector<Byte> bytes((utf16.size() + 1) * sizeof(u16));
    for (usize index = 0; index < utf16.size(); ++index) {
        bytes[index * 2] = static_cast<Byte>(utf16[index] & 0xFFu);
        bytes[index * 2 + 1] =
            static_cast<Byte>((utf16[index] >> 8) & 0xFFu);
    }
    return bytes;
}

void write_le(std::vector<Byte>& bytes, usize offset, u64 value, usize size) {
    for (usize index = 0; index < size; ++index) {
        bytes[offset + index] =
            static_cast<Byte>((value >> (index * 8)) & 0xFFu);
    }
}

void write_fixed_string(
    std::vector<Byte>& bytes,
    usize offset,
    usize capacity,
    std::string_view value,
    bool wide
) {
    if (!wide) {
        const usize count = std::min(value.size(), capacity - 1);
        std::memcpy(bytes.data() + offset, value.data(), count);
        return;
    }

    const std::vector<u16> utf16 = utf8_to_utf16(value);
    const usize count = std::min(utf16.size(), capacity - 1);
    for (usize index = 0; index < count; ++index) {
        write_le(bytes, offset + index * sizeof(u16), utf16[index],
                 sizeof(u16));
    }
}

std::vector<Byte> session_info_ex_payload(
    bool wide,
    const EnvironmentManager& environment
) {
    // WTSINFOEX contains a DWORD Level followed by an 8-byte-aligned
    // WTSINFOEX_LEVEL1 union. The fixed strings use the exact capacities from
    // wtsapi32.h, including their terminating code unit.
    constexpr usize OUTER_DATA_OFFSET = 8;
    const usize winstation_offset = OUTER_DATA_OFFSET + 12;
    const usize user_offset = winstation_offset +
        WINSTATION_NAME_CAPACITY * (wide ? sizeof(u16) : sizeof(char));
    const usize domain_offset = user_offset +
        USER_NAME_CAPACITY * (wide ? sizeof(u16) : sizeof(char));
    const usize strings_end = domain_offset +
        DOMAIN_NAME_CAPACITY * (wide ? sizeof(u16) : sizeof(char));
    const usize times_offset = (strings_end + 7u) & ~usize{7u};
    constexpr usize TIME_FIELD_COUNT = 5;
    constexpr usize COUNTER_FIELD_COUNT = 6;
    const usize counters_offset = times_offset + TIME_FIELD_COUNT * sizeof(u64);
    const usize payload_size =
        counters_offset + COUNTER_FIELD_COUNT * sizeof(u32);

    std::vector<Byte> payload(payload_size);
    write_le(payload, 0, 1, sizeof(u32)); // WTSINFOEX level 1
    write_le(payload, OUTER_DATA_OFFSET, VITREO_SESSION_ID, sizeof(u32));
    write_le(payload, OUTER_DATA_OFFSET + 4, WTS_ACTIVE, sizeof(u32));
    write_le(payload, OUTER_DATA_OFFSET + 8, WTS_SESSIONSTATE_UNLOCK,
             sizeof(u32));

    write_fixed_string(payload, winstation_offset,
                       WINSTATION_NAME_CAPACITY, "Console", wide);
    write_fixed_string(
        payload, user_offset, USER_NAME_CAPACITY,
        environment_or(environment, "USERNAME", platform::host_user_name()), wide);
    write_fixed_string(
        payload, domain_offset, DOMAIN_NAME_CAPACITY,
        environment_or(environment, "USERDOMAIN",
                       environment_or(environment, "COMPUTERNAME", platform::host_computer_name().netbios)),
        wide);

    const u64 now = filetime_now_system_clock();
    // Vitreo owns one local console session for the lifetime of the process.
    // It has no RDP connect/disconnect traffic, so only the current timestamp
    // is populated; unavailable historical timestamps and traffic counters
    // remain zero.
    write_le(payload, times_offset + 4 * sizeof(u64), now, sizeof(u64));
    return payload;
}

std::vector<Byte> session_info_payload(
    bool wide,
    const EnvironmentManager& environment
) {
    // WTSINFO (wtsapi32.h): 8 DWORDs, WinStationName[32], Domain[17],
    // UserName[21], then five 8-byte-aligned LARGE_INTEGER times.
    // W = 216 bytes (measured pBytesReturned 0xD8), A = 144.
    const usize unit = wide ? sizeof(u16) : sizeof(char);
    constexpr usize winstation_offset = 32;
    const usize domain_offset = winstation_offset + 32 * unit;
    const usize user_offset = domain_offset + 17 * unit;
    const usize times_offset = (user_offset + 21 * unit + 7u) & ~usize{7u};
    std::vector<Byte> payload(times_offset + 5 * sizeof(u64));
    write_le(payload, 0, WTS_ACTIVE, sizeof(u32));
    write_le(payload, 4, VITREO_SESSION_ID, sizeof(u32));
    write_fixed_string(payload, winstation_offset, 32, "Console", wide);
    write_fixed_string(
        payload, domain_offset, 17,
        environment_or(environment, "USERDOMAIN",
                       environment_or(environment, "COMPUTERNAME", platform::host_computer_name().netbios)),
        wide);
    write_fixed_string(
        payload, user_offset, 21,
        environment_or(environment, "USERNAME", platform::host_user_name()), wide);
    // Same policy as WTSINFOEX: one local console session with no RDP
    // history, so only CurrentTime is populated.
    write_le(payload, times_offset + 4 * sizeof(u64), filetime_now_system_clock(),
             sizeof(u64));
    return payload;
}

bool make_payload(
    WtsInfoClass info_class,
    bool wide,
    const EnvironmentManager& environment,
    std::vector<Byte>& payload
) {
    switch (info_class) {
    case WtsInfoClass::InitialProgram:
    case WtsInfoClass::ApplicationName:
    case WtsInfoClass::WorkingDirectory:
    case WtsInfoClass::ClientName:
    case WtsInfoClass::ClientDirectory:
        payload = string_payload("", wide);
        return true;
    case WtsInfoClass::SessionId:
        payload = scalar_payload(VITREO_SESSION_ID, sizeof(u32));
        return true;
    case WtsInfoClass::UserName:
        payload = string_payload(
            environment_or(environment, "USERNAME", platform::host_user_name()), wide);
        return true;
    case WtsInfoClass::WinStationName:
        payload = string_payload("Console", wide);
        return true;
    case WtsInfoClass::DomainName:
        payload = string_payload(
            environment_or(environment, "USERDOMAIN",
                           environment_or(
                               environment, "COMPUTERNAME", platform::host_computer_name().netbios)),
            wide);
        return true;
    case WtsInfoClass::ConnectState:
        // WTSActive: a user is logged on and connected to this console session.
        payload = scalar_payload(0, sizeof(u32));
        return true;
    case WtsInfoClass::ClientHardwareId:
        // Reserved by Windows and documented to return zero.
        payload = scalar_payload(0, sizeof(u32));
        return true;
    case WtsInfoClass::ClientProtocolType:
        // Zero identifies the physical console rather than RDP.
        payload = scalar_payload(0, sizeof(u16));
        return true;
    case WtsInfoClass::SessionInfo:
        payload = session_info_payload(wide, environment);
        return true;
    case WtsInfoClass::SessionInfoEx:
        payload = session_info_ex_payload(wide, environment);
        return true;
    case WtsInfoClass::IsRemoteSession:
        // A BOOLEAN: one byte (measured pBytesReturned == 1).
        payload = scalar_payload(0, 1);
        return true;
    default:
        return false;
    }
}

void query_session_information(
    Marshaler& m,
    GlobalLocalManager& allocations,
    const EnvironmentManager& environment,
    bool wide
) {
    (void)m.arg(0);  // hServer: not validated (measured: 0x1234 -> TRUE)
    const u32 session_id = static_cast<u32>(m.arg(1));
    const u32 raw_class = static_cast<u32>(m.arg(2));
    const auto info_class = static_cast<WtsInfoClass>(raw_class);
    const GuestAddr buffer_out = m.arg_ptr(3);
    const GuestAddr bytes_out = m.arg_ptr(4);

    // Measured on Windows 11 (tools/oracle_probe/s7_misc_probe.expected,
    // interactive session, x86 = x64). Every failure leaves *ppBuffer and
    // *pBytesReturned untouched.
    //  - NULL ppBuffer/pBytesReturned: ERROR_INVALID_USER_BUFFER.
    //  - class > WTSIsRemoteSession (29): ERROR_INVALID_PARAMETER.
    //  - WTSIdleTime..WTSOutgoingFrames (17-22, "not used"):
    //    ERROR_NOT_SUPPORTED, for any session.
    //  - WTSSessionId echoes the requested id, even for a session that
    //    does not exist; every other class on such a session is
    //    ERROR_FILE_NOT_FOUND.
    if (buffer_out == 0 || bytes_out == 0) {
        set_last_error(1784u);  // ERROR_INVALID_USER_BUFFER
        m.set_return(0);
        return;
    }
    if (raw_class > static_cast<u32>(WtsInfoClass::IsRemoteSession)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (raw_class >= 17 && raw_class <= 22) {
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(0);
        return;
    }
    const bool current = session_id == WTS_CURRENT_SESSION ||
                         session_id == VITREO_SESSION_ID;
    std::vector<Byte> payload;
    if (info_class == WtsInfoClass::SessionId) {
        payload = scalar_payload(current ? VITREO_SESSION_ID : session_id,
                                 sizeof(u32));
    } else if (!current) {
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        m.set_return(0);
        return;
    } else if (!make_payload(info_class, wide, environment, payload)) {
        static std::once_flag once;
        std::call_once(once, [raw_class] {
            std::fprintf(stderr,
                "[vitreo] UNIMPLEMENTED wtsapi32!WTSQuerySessionInformation: "
                "info class %u\n", raw_class);
        });
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(0);
        return;
    }

    const u64 allocation = allocations.global_alloc(GPTR, payload.size());
    if (allocation == 0) {
        m.set_return(0);
        return;
    }
    bool wrote_payload = true;
    for (usize index = 0; index < payload.size(); ++index) {
        if (m.write_u8(allocation + index, payload[index]).is_err()) {
            wrote_payload = false;
            break;
        }
    }
    if (!wrote_payload ||
        m.write_ptr(buffer_out, allocation).is_err() ||
        m.write_u32(bytes_out, static_cast<u32>(payload.size())).is_err()) {
        (void)allocations.global_free(allocation);
        (void)m.write_ptr(buffer_out, 0);
        (void)m.write_u32(bytes_out, 0);
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    // Success leaves ERROR_NO_TOKEN behind for the classes that look up
    // the session user, and clears it for the protocol/remote queries
    // (measured); WTSSessionId leaves it untouched.
    switch (info_class) {
    case WtsInfoClass::ConnectState:
    case WtsInfoClass::UserName:
    case WtsInfoClass::WinStationName:
    case WtsInfoClass::SessionInfo:
        set_last_error(1008u);  // ERROR_NO_TOKEN
        break;
    case WtsInfoClass::ClientProtocolType:
    case WtsInfoClass::IsRemoteSession:
        set_last_error(0);
        break;
    default:
        break;
    }
    VITREO_TRACE(
        "[wtsapi32] WTSQuerySessionInformation%c session=%u class=%u "
        "-> TRUE buffer=0x%llx bytes=%zu\n",
        wide ? 'W' : 'A', session_id, static_cast<u32>(info_class),
        static_cast<unsigned long long>(allocation), payload.size());
    m.set_return(1);
}

/// What the wtsapi32 exports reach: both outlive the registry (the
/// handlers captured them by reference).
struct Wtsapi32Ctx {
    GlobalLocalManager& allocations;
    const EnvironmentManager& environment;
    SessionMessagePresenter presenter;
};

/// The sessions of this server: Vitreo runs every guest in one interactive
/// console session (the id WTSQuerySessionInformation and
/// ProcessIdToSessionId report). WTS_CURRENT_SESSION names it.
[[nodiscard]] bool is_vitreo_session(u32 session_id) {
    return session_id == WTS_CURRENT_SESSION || session_id == VITREO_SESSION_ID;
}

void report_once(std::once_flag& once, const char* what) {
    std::call_once(once, [what] { std::fprintf(stderr, "[vitreo] UNIMPLEMENTED %s\n", what); });
}

// BOOL WTSEnumerateSessions{W,A}(HANDLE hServer, DWORD Reserved, DWORD Version,
//     PWTS_SESSION_INFO* ppSessionInfo, DWORD* pCount)
// Learn: Reserved must be 0, Version must be 1; the array is freed with
// WTSFreeMemory. Measured (wine_staples_security_probe, x86 = x64): both
// outputs are cleared before anything is checked (*ppSessionInfo = NULL,
// *pCount = 0, each when its pointer is not NULL); a NULL output is
// ERROR_INVALID_USER_BUFFER, a bad Reserved / Version ERROR_INVALID_PARAMETER;
// success leaves last error 0. WTS_SESSION_INFO is {DWORD SessionId; LPTSTR
// pWinStationName; WTS_CONNECTSTATE_CLASS State} (24 bytes x64, 12 x86).
// Vitreo's one session is the active console session "Console".
void enumerate_sessions(Marshaler& m, GlobalLocalManager& allocations, bool wide) {
    const u64 server = m.arg(0);
    const u32 reserved = m.arg32(1);
    const u32 version = m.arg32(2);
    const GuestAddr info_out = m.arg_ptr(3);
    const GuestAddr count_out = m.arg_ptr(4);
    if (info_out != 0) (void)m.write_ptr(info_out, 0);
    if (count_out != 0) (void)m.write_u32(count_out, 0);
    if (info_out == 0 || count_out == 0) {
        set_last_error(1784u);  // ERROR_INVALID_USER_BUFFER
        m.set_return(0);
        return;
    }
    if (reserved != 0 || version != 1) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (server != WTS_CURRENT_SERVER_HANDLE) {
        // Vitreo hands out no server handles (no WTSOpenServer); Windows
        // faults inside wtsapi32 on a value that is not one.
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    const bool is64 = m.cpu_is_64bit();
    const usize entry = is64 ? 24 : 12;
    const usize name_off = is64 ? 8 : 4;
    const usize state_off = is64 ? 16 : 8;
    std::vector<Byte> block(entry);
    write_le(block, 0, VITREO_SESSION_ID, 4);
    write_le(block, state_off, WTS_ACTIVE, 4);
    const std::vector<Byte> name = string_payload("Console", wide);
    const usize strings = block.size();
    block.insert(block.end(), name.begin(), name.end());
    const u64 allocation = allocations.global_alloc(GPTR, block.size());
    if (allocation == 0) {
        set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        m.set_return(0);
        return;
    }
    write_le(block, name_off, allocation + strings, is64 ? 8 : 4);
    if (m.memory().write_bytes(allocation, block.data(), block.size()).is_err()) {
        (void)allocations.global_free(allocation);
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    (void)m.write_ptr(info_out, allocation);
    (void)m.write_u32(count_out, 1);
    set_last_error(0);
    m.set_return(1);
}

/// WTSLogoffSession / WTSDisconnectSession(HANDLE hServer, DWORD SessionId,
/// BOOL bWait). Measured: a session that does not exist is
/// ERROR_FILE_NOT_FOUND whatever bWait is. The console session holds every
/// guest of the capsule and the Mac user's own login: a guest may neither
/// log it off (ExitWindowsEx(EWX_LOGOFF) refuses the same way) nor
/// disconnect it, so that request fails where it is made.
void end_session(Marshaler& m, bool logoff) {
    const u64 server = m.arg(0);
    const u32 session = m.arg32(1);
    (void)m.arg32(2);  // bWait
    if (server != WTS_CURRENT_SERVER_HANDLE) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    if (!is_vitreo_session(session)) {
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        m.set_return(0);
        return;
    }
    static std::once_flag logoff_once, disconnect_once;
    if (logoff) {
        report_once(logoff_once, "wtsapi32!WTSLogoffSession: logging off the console session");
    } else {
        report_once(disconnect_once, "wtsapi32!WTSDisconnectSession: disconnecting the console session");
    }
    set_last_error(error_codes::ERROR_NOT_SUPPORTED);
    m.set_return(0);
}

/// Read a WTSSendMessage string: at most `bytes` bytes, stopping at a NUL.
[[nodiscard]] std::string read_counted(Marshaler& m, GuestAddr text, u32 bytes, bool wide) {
    if (text == 0) return {};
    if (!wide) {
        std::string out;
        for (u32 i = 0; i < bytes; ++i) {
            const u8 c = m.read_u8(text + i).value_or(0);
            if (c == 0) break;
            out.push_back(static_cast<char>(c));
        }
        return out;
    }
    std::vector<u16> units;
    for (u32 i = 0; i < bytes / 2; ++i) {
        const u16 c = m.read_u16(text + i * 2).value_or(0);
        if (c == 0) break;
        units.push_back(c);
    }
    return utf16_to_utf8(units.data(), static_cast<int>(units.size()));
}

// BOOL WTSSendMessage{W,A}(HANDLE hServer, DWORD SessionId, LPTSTR pTitle,
//     DWORD TitleLength, LPTSTR pMessage, DWORD MessageLength, DWORD Style,
//     DWORD Timeout, DWORD* pResponse, BOOL bWait) -- 10 args, stdcall 40.
// Learn: a message box on the session's desktop; Style is MessageBox's
// uType; Timeout in seconds (0 = wait for the user) yields IDTIMEOUT;
// bWait FALSE returns at once with IDASYNC. Measured: a session that does
// not exist is ERROR_FILE_NOT_FOUND with *pResponse untouched (bWait TRUE or
// FALSE). The lengths are byte counts.
void send_message(Marshaler& m, const Wtsapi32Ctx& c, bool wide) {
    constexpr u32 IDASYNC = 32001;
    const u64 server = m.arg(0);
    const u32 session = m.arg32(1);
    const GuestAddr title = m.arg_ptr(2);
    const u32 title_bytes = m.arg32(3);
    const GuestAddr text = m.arg_ptr(4);
    const u32 text_bytes = m.arg32(5);
    const u32 style = m.arg32(6);
    const u32 timeout = m.arg32(7);
    const GuestAddr response = m.arg_ptr(8);
    const bool wait = m.arg32(9) != 0;
    if (server != WTS_CURRENT_SERVER_HANDLE) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    if (!is_vitreo_session(session)) {
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        m.set_return(0);
        return;
    }
    if (!c.presenter) {
        static std::once_flag once;
        report_once(once, "wtsapi32!WTSSendMessage: no desktop to show the message on");
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(0);
        return;
    }
    std::string caption = read_counted(m, title, title_bytes, wide);
    std::string body = read_counted(m, text, text_bytes, wide);
    std::fprintf(stderr, "[msgbox] WTSSendMessage%c: [%s] '%s' style=0x%x timeout=%u wait=%d\n",
                 wide ? 'W' : 'A', caption.c_str(), body.c_str(), style, timeout, wait ? 1 : 0);
    if (!wait) {
        std::thread([presenter = c.presenter, caption = std::move(caption),
                     body = std::move(body), style, timeout] {
            (void)presenter(caption, body, style, timeout);
        }).detach();
        if (response != 0) (void)m.write_u32(response, IDASYNC);
        m.set_return(1);
        return;
    }
    const i32 result = c.presenter(caption, body, style, timeout);
    if (result == 0) {
        m.set_return(0);
        return;
    }
    if (response != 0) (void)m.write_u32(response, static_cast<u32>(result));
    m.set_return(1);
}

void wtsapi32_WTSGetActiveConsoleSessionId(Marshaler& m) { m.set_return(VITREO_SESSION_ID); }

void wtsapi32_WTSQuerySessionInformationW(Marshaler& m, Wtsapi32Ctx& c) {
            query_session_information(
                m, c.allocations, c.environment, true);
}

void wtsapi32_WTSQuerySessionInformationA(Marshaler& m, Wtsapi32Ctx& c) {
            query_session_information(
                m, c.allocations, c.environment, false);
}

void wtsapi32_WTSFreeMemory(Marshaler& m, Wtsapi32Ctx& c) {
            (void)c.allocations.global_free(m.arg_ptr(0));
}

void wtsapi32_WTSEnumerateSessionsW(Marshaler& m, Wtsapi32Ctx& c) {
    enumerate_sessions(m, c.allocations, true);
}
void wtsapi32_WTSEnumerateSessionsA(Marshaler& m, Wtsapi32Ctx& c) {
    enumerate_sessions(m, c.allocations, false);
}
void wtsapi32_WTSLogoffSession(Marshaler& m) { end_session(m, true); }
void wtsapi32_WTSDisconnectSession(Marshaler& m) { end_session(m, false); }
void wtsapi32_WTSSendMessageW(Marshaler& m, Wtsapi32Ctx& c) { send_message(m, c, true); }
void wtsapi32_WTSSendMessageA(Marshaler& m, Wtsapi32Ctx& c) { send_message(m, c, false); }

constexpr ExportRow<Wtsapi32Ctx> kWtsapi32Exports[] = {
    row<Wtsapi32Ctx, wtsapi32_WTSGetActiveConsoleSessionId>("WTSGetActiveConsoleSessionId", 0, 0),
    row<Wtsapi32Ctx, wtsapi32_WTSQuerySessionInformationW>("WTSQuerySessionInformationW", 0, 20),
    row<Wtsapi32Ctx, wtsapi32_WTSQuerySessionInformationA>("WTSQuerySessionInformationA", 0, 20),
    row<Wtsapi32Ctx, wtsapi32_WTSFreeMemory>("WTSFreeMemory", 0, 4),
    row<Wtsapi32Ctx, wtsapi32_WTSEnumerateSessionsW>("WTSEnumerateSessionsW", 0, 20),
    row<Wtsapi32Ctx, wtsapi32_WTSEnumerateSessionsA>("WTSEnumerateSessionsA", 0, 20),
    row<Wtsapi32Ctx, wtsapi32_WTSLogoffSession>("WTSLogoffSession", 0, 12),
    row<Wtsapi32Ctx, wtsapi32_WTSDisconnectSession>("WTSDisconnectSession", 0, 12),
    row<Wtsapi32Ctx, wtsapi32_WTSSendMessageW>("WTSSendMessageW", 0, 40),
    row<Wtsapi32Ctx, wtsapi32_WTSSendMessageA>("WTSSendMessageA", 0, 40),
};

} // namespace

DllExports create_wtsapi32_thunks(
    GlobalLocalManager& allocations,
    const EnvironmentManager& environment,
    SessionMessagePresenter presenter
) {
    DllExports exports;
    exports.entries.reserve(10);
    auto ctx = std::make_shared<Wtsapi32Ctx>(
        Wtsapi32Ctx{allocations, environment, std::move(presenter)});
    append_rows(exports, kWtsapi32Exports, ctx);
    return exports;
}

} // namespace vitreo::winapi::wtsapi32
