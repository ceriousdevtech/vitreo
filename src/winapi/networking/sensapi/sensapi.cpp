// SPDX-License-Identifier: LGPL-2.1-only

/// @file sensapi.cpp
/// @brief sensapi.dll: IsNetworkAlive and IsDestinationReachableA/W.

#include "winapi/networking/sensapi/sensapi.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

namespace vitreo::winapi::inline sensapi {

namespace {

// BOOL IsNetworkAlive(LPDWORD lpdwFlags); NETWORK_ALIVE_LAN = 1
void sensapi_IsNetworkAlive(Marshaler& m) {
    const GuestAddr flags = m.arg_ptr(0);
    if (flags) (void)m.write_u32(flags, 1u);
    m.set_return(1);
}

// BOOL IsDestinationReachable{A,W}(LPCTSTR lpszDestination, LPQOCINFO lpQOCInfo)
// Learn: "Windows Vista and later ... This function is not supported and
// always returns ERROR_CALL_NOT_IMPLEMENTED." Measured on Windows 11
// (tools/oracle_probe/wine_staples_misc_probe.c, "-- IsDestinationReachable",
// x86 and x64): FALSE with last error ERROR_CALL_NOT_IMPLEMENTED for every
// destination, NULL included; the QOCINFO (dwSize too) is not written.
void sensapi_IsDestinationReachable(Marshaler& m) {
    (void)m.arg_ptr(0);
    (void)m.arg_ptr(1);
    set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
    m.set_return(0);
}

constexpr ExportRow<void> kSensapiExports[] = {
    row<void, sensapi_IsNetworkAlive>("IsNetworkAlive", 0, 4),
    row<void, sensapi_IsDestinationReachable>("IsDestinationReachableA", 0, 8),
    row<void, sensapi_IsDestinationReachable>("IsDestinationReachableW", 0, 8),
};

}  // namespace

DllExports create_sensapi_thunks() {
    DllExports exports;
    append_rows(exports, kSensapiExports);
    return exports;
}

}  // namespace vitreo::winapi::sensapi
