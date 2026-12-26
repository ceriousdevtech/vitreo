/// @file mpr.cpp
/// @brief Multiple Provider Router: WNetGetUniversalNameA/W and the WNet
/// enumeration, query and connection entry points.
///
/// Vitreo has no network providers (no SMB client, no network
/// neighbourhood). Every WNet entry point therefore answers what the
/// router answers when no provider takes the request. The argument checks
/// that run first, and the error each case reports, are measured on Windows 11
/// (tools/oracle_probe/wine_staples_misc_probe.c, "-- mpr";
/// tests/oracle_data/wine_staples_misc_probe{32,64}.expected); the router sets
/// the last error to the code it returns.

#include "mpr.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <cctype>
#include <cstdio>
#include <mutex>

namespace vitreo::winapi::inline mpr {
namespace {

constexpr u32 ERROR_BAD_DEVICE = 1200;
constexpr u32 ERROR_NOT_CONNECTED = 2250;
constexpr u32 ERROR_BAD_NET_NAME = 67;
constexpr u32 ERROR_INVALID_ADDRESS = 487;
constexpr u32 ERROR_BAD_PROVIDER = 1204;
constexpr u32 ERROR_NO_NETWORK = 1222;

// winnetwk.h (Windows SDK 10.0.26100.0).
constexpr u32 RESOURCE_CONNECTED = 1;
constexpr u32 RESOURCE_GLOBALNET = 2;
constexpr u32 RESOURCETYPE_DISK = 1;
constexpr u32 RESOURCETYPE_PRINT = 2;
constexpr u32 RESOURCEUSAGE_CONNECTABLE = 0x01;
constexpr u32 RESOURCEUSAGE_CONTAINER = 0x02;
constexpr u32 RESOURCEUSAGE_NOLOCALDEVICE = 0x04;
constexpr u32 RESOURCEUSAGE_SIBLING = 0x08;
constexpr u32 RESOURCEUSAGE_ATTACHED = 0x10;
constexpr u32 RESOURCEUSAGE_RESERVED = 0x80000000;
constexpr u32 kKnownUsage = RESOURCEUSAGE_CONNECTABLE | RESOURCEUSAGE_CONTAINER |
                            RESOURCEUSAGE_NOLOCALDEVICE | RESOURCEUSAGE_SIBLING |
                            RESOURCEUSAGE_ATTACHED | RESOURCEUSAGE_RESERVED;
constexpr u32 kKnownConnectFlags =
    0x00000001 | 0x00000002 | 0x00000004 | 0x00000008 | 0x00000010 |  // UPDATE_PROFILE..PROMPT
    0x00000020 | 0x00000040 | 0x00000080 | 0x00000100 | 0x00000200 |  // NEED_DRIVE..CURRENT_MEDIA
    0x00000400 | 0x00000800 | 0x00001000 | 0x00002000 | 0x00004000 |  // DEFERRED..REQUIRE_INTEGRITY
    0x00008000 | 0x00010000 | 0x00040000;                            // PRIVACY, WRITE_THROUGH, GLOBAL_MAPPING

/// The router reports its result as the return value and the last error.
void wnet_return(Marshaler& m, u32 code) {
    set_last_error(code);
    m.set_return(code);
}

/// NETRESOURCE: four DWORDs, then lpLocalName, lpRemoteName, lpComment,
/// lpProvider (pointer-sized).
struct NetResourceFields {
    u32 type = 0;
    GuestAddr local_name = 0;
    GuestAddr remote_name = 0;
    GuestAddr provider = 0;
};

bool read_net_resource(Marshaler& m, GuestAddr at, NetResourceFields& out) {
    const u32 ptr = m.cpu_is_64bit() ? 8u : 4u;
    auto type = m.read_u32(at + 4);
    auto local = m.read_ptr(at + 16);
    auto remote = m.read_ptr(at + 16 + ptr);
    auto provider = m.read_ptr(at + 16 + 3 * ptr);
    if (type.is_err() || local.is_err() || remote.is_err() || provider.is_err()) return false;
    out.type = type.value();
    out.local_name = static_cast<GuestAddr>(local.value());
    out.remote_name = static_cast<GuestAddr>(remote.value());
    out.provider = static_cast<GuestAddr>(provider.value());
    return true;
}

/// A non-NULL, non-empty string (the first character is enough).
bool has_text(Marshaler& m, GuestAddr at, bool wide) {
    if (at == 0) return false;
    if (wide) {
        auto c = m.memory().read_u16(at);
        return c.is_ok() && c.value() != 0;
    }
    auto c = m.memory().read_u8(at);
    return c.is_ok() && c.value() != 0;
}
constexpr u32 UNIVERSAL_NAME_INFO_LEVEL = 1;
constexpr u32 REMOTE_NAME_INFO_LEVEL = 2;

bool is_drive_path(const std::string& path) {
    if (path.size() < 2) return false;
    const unsigned char drive = static_cast<unsigned char>(path[0]);
    return std::isalpha(drive) != 0 && path[1] == ':';
}

void wnet_get_universal_name(Marshaler& m, bool wide) {
    const GuestAddr path_address = m.arg_ptr(0);
    const u32 info_level = static_cast<u32>(m.arg(1));
    const GuestAddr size_address = m.arg_ptr(3);
    if (path_address == 0 || size_address == 0) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    if (info_level != UNIVERSAL_NAME_INFO_LEVEL &&
        info_level != REMOTE_NAME_INFO_LEVEL) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }

    const auto path = wide ? m.read_wide_string(path_address)
                           : m.read_ansi_string(path_address);
    if (path.is_err() || !is_drive_path(path.value())) {
        m.set_return(ERROR_BAD_DEVICE);
        return;
    }

    // Learn: ERROR_NOT_CONNECTED if the device is not redirected. Vitreo's
    // capsule volumes are local, so a drive-based path has no UNC form.
    m.set_return(ERROR_NOT_CONNECTED);
}

// DWORD WNetOpenEnumW(DWORD dwScope, DWORD dwType, DWORD dwUsage,
//                     LPNETRESOURCEW lpNetResource, LPHANDLE lphEnum)
// Measured order: dwScope outside 1..6 -> ERROR_INVALID_PARAMETER;
// dwType with a bit other than DISK/PRINT -> ERROR_INVALID_PARAMETER;
// RESOURCE_GLOBALNET with an unknown dwUsage bit -> ERROR_INVALID_PARAMETER
// (other scopes ignore dwUsage and lpNetResource); lphEnum NULL ->
// ERROR_INVALID_ADDRESS. A request no provider serves (scope 6 on Windows,
// every scope here) is ERROR_NO_NETWORK; *lphEnum is not written.
void mpr_WNetOpenEnumW(Marshaler& m) {
    const u32 scope = m.arg32(0);
    const u32 type = m.arg32(1);
    const u32 usage = m.arg32(2);
    (void)m.arg_ptr(3);
    const GuestAddr handle_out = m.arg_ptr(4);
    if (scope < RESOURCE_CONNECTED || scope > 6) return wnet_return(m, error_codes::ERROR_INVALID_PARAMETER);
    if ((type & ~(RESOURCETYPE_DISK | RESOURCETYPE_PRINT)) != 0) {
        return wnet_return(m, error_codes::ERROR_INVALID_PARAMETER);
    }
    if (scope == RESOURCE_GLOBALNET && (usage & ~kKnownUsage) != 0) {
        return wnet_return(m, error_codes::ERROR_INVALID_PARAMETER);
    }
    if (handle_out == 0) return wnet_return(m, ERROR_INVALID_ADDRESS);
    wnet_return(m, ERROR_NO_NETWORK);
}

// DWORD WNetEnumResourceW(HANDLE hEnum, LPDWORD lpcCount, LPVOID lpBuffer,
//                         LPDWORD lpBufferSize)
// DWORD WNetCloseEnum(HANDLE hEnum)
// Learn: ERROR_NO_NETWORK "is tested before hEnum is tested for validity".
// With no provider WNetOpenEnum never returns a handle, so both report it.
void mpr_WNetEnumResourceW(Marshaler& m) {
    (void)m.arg(0);
    (void)m.arg_ptr(1);
    (void)m.arg_ptr(2);
    (void)m.arg_ptr(3);
    wnet_return(m, ERROR_NO_NETWORK);
}

void mpr_WNetCloseEnum(Marshaler& m) {
    (void)m.arg(0);
    wnet_return(m, ERROR_NO_NETWORK);
}

// DWORD WNetGetResourceInformationW(LPNETRESOURCEW lpNetResource,
//     LPVOID lpBuffer, LPDWORD lpcbBuffer, LPWSTR* lplpSystem)
// Measured: a NULL lpNetResource, lpcbBuffer or lplpSystem ->
// ERROR_INVALID_ADDRESS; an lpProvider no installed provider matches ->
// ERROR_BAD_PROVIDER; otherwise a name no provider recognises (NULL, empty,
// a local path) -> ERROR_BAD_NET_NAME. Nothing is written.
void wnet_get_resource_information(Marshaler& m, bool wide) {
    const GuestAddr resource = m.arg_ptr(0);
    (void)m.arg_ptr(1);
    const GuestAddr size = m.arg_ptr(2);
    const GuestAddr system = m.arg_ptr(3);
    if (resource == 0 || size == 0 || system == 0) return wnet_return(m, ERROR_INVALID_ADDRESS);
    NetResourceFields f;
    if (!read_net_resource(m, resource, f)) return wnet_return(m, ERROR_INVALID_ADDRESS);
    if (has_text(m, f.provider, wide)) return wnet_return(m, ERROR_BAD_PROVIDER);
    wnet_return(m, ERROR_BAD_NET_NAME);
}

void mpr_WNetGetResourceInformationW(Marshaler& m) { wnet_get_resource_information(m, true); }

// DWORD WNetGetResourceParentW(LPNETRESOURCEW lpNetResource, LPVOID lpBuffer,
//                              LPDWORD lpcbBuffer)
// Measured: NULL lpNetResource -> ERROR_INVALID_ADDRESS; NULL lpRemoteName ->
// ERROR_BAD_NET_NAME; otherwise the provider (required, Learn) is looked up
// and none matches -> ERROR_BAD_PROVIDER, with or without lpProvider.
void wnet_get_resource_parent(Marshaler& m) {
    const GuestAddr resource = m.arg_ptr(0);
    (void)m.arg_ptr(1);
    (void)m.arg_ptr(2);
    if (resource == 0) return wnet_return(m, ERROR_INVALID_ADDRESS);
    NetResourceFields f;
    if (!read_net_resource(m, resource, f)) return wnet_return(m, ERROR_INVALID_ADDRESS);
    if (f.remote_name == 0) return wnet_return(m, ERROR_BAD_NET_NAME);
    wnet_return(m, ERROR_BAD_PROVIDER);
}

void mpr_WNetGetResourceParentW(Marshaler& m) { wnet_get_resource_parent(m); }

// DWORD WNetAddConnection2{W,A}(LPNETRESOURCE lpNetResource, LPCTSTR
//     lpPassword, LPCTSTR lpUserName, DWORD dwFlags)
// NULL lpNetResource -> ERROR_INVALID_ADDRESS (measured). Learn:
// ERROR_INVALID_PARAMETER for a dwType other than ANY/DISK/PRINT or an
// unknown dwFlags bit; ERROR_BAD_PROVIDER for an lpProvider no provider
// matches. With no provider the connection cannot be made:
// ERROR_NO_NETWORK ("The network is unavailable").
void wnet_add_connection2(Marshaler& m, bool wide) {
    const GuestAddr resource = m.arg_ptr(0);
    (void)m.arg_ptr(1);
    (void)m.arg_ptr(2);
    const u32 flags = m.arg32(3);
    if (resource == 0) return wnet_return(m, ERROR_INVALID_ADDRESS);
    NetResourceFields f;
    if (!read_net_resource(m, resource, f)) return wnet_return(m, ERROR_INVALID_ADDRESS);
    if ((f.type & ~(RESOURCETYPE_DISK | RESOURCETYPE_PRINT)) != 0 ||
        f.type == (RESOURCETYPE_DISK | RESOURCETYPE_PRINT) ||
        (flags & ~kKnownConnectFlags) != 0) {
        return wnet_return(m, error_codes::ERROR_INVALID_PARAMETER);
    }
    if (has_text(m, f.provider, wide)) return wnet_return(m, ERROR_BAD_PROVIDER);
    static std::once_flag once;
    std::call_once(once, [] {
        std::fprintf(stderr,
                     "[vitreo] UNIMPLEMENTED mpr!WNetAddConnection2: no network provider "
                     "(no SMB client); ERROR_NO_NETWORK\n");
    });
    wnet_return(m, ERROR_NO_NETWORK);
}

void mpr_WNetAddConnection2W(Marshaler& m) { wnet_add_connection2(m, true); }

void mpr_WNetAddConnection2A(Marshaler& m) { wnet_add_connection2(m, false); }

// DWORD WNetGetConnectionW(LPCWSTR lpLocalName, LPWSTR lpRemoteName,
//                          LPDWORD lpnLength)
// Measured on Windows 11 (wine_staples_payload_probe "-- mpr"): a drive
// letter with a colon ("C:", "z:"), redirected or not, -> ERROR_NOT_CONNECTED
// (no capsule drive is a network redirection); LPT1 / LPT1: ->
// ERROR_FILE_NOT_FOUND; anything else ("C", "C:\\", a UNC path, "") ->
// ERROR_BAD_DEVICE; NULL lpLocalName -> ERROR_INVALID_ADDRESS. Nothing is
// written. A NULL lpnLength faults on Windows; here it is
// ERROR_INVALID_ADDRESS.
void mpr_WNetGetConnectionW(Marshaler& m) {
    const GuestAddr local = m.arg_ptr(0);
    (void)m.arg_ptr(1);
    const GuestAddr length = m.arg_ptr(2);
    if (local == 0 || length == 0) return wnet_return(m, ERROR_INVALID_ADDRESS);
    auto name = m.read_wide_string(local);
    if (name.is_err()) return wnet_return(m, ERROR_INVALID_ADDRESS);
    std::string n = name.value();
    for (char& c : n) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (n.size() == 2 && std::isalpha(static_cast<unsigned char>(n[0])) != 0 && n[1] == ':') {
        return wnet_return(m, ERROR_NOT_CONNECTED);
    }
    if (n.size() >= 4 && n.compare(0, 3, "LPT") == 0 && n[3] >= '1' && n[3] <= '9' &&
        (n.size() == 4 || (n.size() == 5 && n[4] == ':'))) {
        return wnet_return(m, error_codes::ERROR_FILE_NOT_FOUND);
    }
    wnet_return(m, ERROR_BAD_DEVICE);
}

void mpr_WNetGetUniversalNameW(Marshaler& m) { wnet_get_universal_name(m, true); }

void mpr_WNetGetUniversalNameA(Marshaler& m) { wnet_get_universal_name(m, false); }

constexpr ExportRow<void> kMprExports[] = {
    row<void, mpr_WNetGetUniversalNameW>("WNetGetUniversalNameW", 0, 16),
    row<void, mpr_WNetGetUniversalNameA>("WNetGetUniversalNameA", 0, 16),
    row<void, mpr_WNetOpenEnumW>("WNetOpenEnumW", 0, 20),
    row<void, mpr_WNetEnumResourceW>("WNetEnumResourceW", 0, 16),
    row<void, mpr_WNetCloseEnum>("WNetCloseEnum", 0, 4),
    row<void, mpr_WNetGetResourceInformationW>("WNetGetResourceInformationW", 0, 16),
    row<void, mpr_WNetGetResourceParentW>("WNetGetResourceParentW", 0, 12),
    row<void, mpr_WNetAddConnection2W>("WNetAddConnection2W", 0, 16),
    row<void, mpr_WNetAddConnection2A>("WNetAddConnection2A", 0, 16),
    row<void, mpr_WNetGetConnectionW>("WNetGetConnectionW", 0, 12),
};

}  // namespace

DllExports create_mpr_thunks() {
    DllExports exports;
    append_rows(exports, kMprExports);
    return exports;
}

}  // namespace vitreo::winapi::mpr
