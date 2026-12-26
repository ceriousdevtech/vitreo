#include "tapi32.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"

#include <utility>
#include <vitreo/diagnostics.hpp>

namespace vitreo::winapi::inline tapi32 {
namespace {

// [MS-TRP] LINEERR_Constants
constexpr u32 LINEERR_INVALPOINTER = 0x80000035u;
constexpr u32 LINEERR_NODRIVER = 0x80000043u;
constexpr u32 LINEERR_UNINITIALIZED = 0x80000050u;

void return_lineerr(Marshaler& m, u32 err) {
    m.set_return(static_cast<u64>(err));
}

void fail_uninitialized(Marshaler& m, u32 argc) {
    for (u32 i = 0; i < argc; ++i) {
        (void)m.arg(i);
    }
    VITREO_TRACE("[tapi32] line* -> LINEERR_UNINITIALIZED\n");
    return_lineerr(m, LINEERR_UNINITIALIZED);
}

void impl_lineInitialize(Marshaler& m) {
    // LONG lineInitialize(LPHLINEAPP, HINSTANCE, LINECALLBACK, LPCSTR, LPDWORD)
    const GuestAddr app = m.arg_ptr(0);
    (void)m.arg(1);
    (void)m.arg(2);
    (void)m.arg(3);
    const GuestAddr num_devs = m.arg_ptr(4);
    if (app == 0 || num_devs == 0) {
        return_lineerr(m, LINEERR_INVALPOINTER);
        return;
    }
    // No telephony service provider is installed. Do not invent a line
    // device or a usage handle.
    VITREO_TRACE("[tapi32] lineInitialize -> LINEERR_NODRIVER\n");
    return_lineerr(m, LINEERR_NODRIVER);
}

void tapi32_lineShutdown(Marshaler& m) { fail_uninitialized(m, 1); }
void tapi32_lineNegotiateAPIVersion(Marshaler& m) { fail_uninitialized(m, 6); }
void tapi32_lineGetDevCaps(Marshaler& m) { fail_uninitialized(m, 5); }
void tapi32_lineOpen(Marshaler& m) { fail_uninitialized(m, 9); }
void tapi32_lineClose(Marshaler& m) { fail_uninitialized(m, 1); }
void tapi32_lineGetID(Marshaler& m) { fail_uninitialized(m, 6); }
void tapi32_lineMakeCall(Marshaler& m) { fail_uninitialized(m, 5); }
void tapi32_lineAnswer(Marshaler& m) { fail_uninitialized(m, 3); }
void tapi32_lineDrop(Marshaler& m) { fail_uninitialized(m, 3); }
void tapi32_lineDeallocateCall(Marshaler& m) { fail_uninitialized(m, 1); }
void tapi32_lineGetCallStatus(Marshaler& m) { fail_uninitialized(m, 2); }
void tapi32_lineTranslateAddress(Marshaler& m) { fail_uninitialized(m, 7); }

// stdcall bytes are 4 per argument.
constexpr ExportRow<void> kTapi32Exports[] = {
    row<void, impl_lineInitialize>("lineInitialize", 0, 20),
    row<void, tapi32_lineShutdown>("lineShutdown", 0, 4),
    row<void, tapi32_lineNegotiateAPIVersion>("lineNegotiateAPIVersion", 0, 24),
    row<void, tapi32_lineGetDevCaps>("lineGetDevCaps", 0, 20),
    row<void, tapi32_lineOpen>("lineOpen", 0, 36),
    row<void, tapi32_lineClose>("lineClose", 0, 4),
    row<void, tapi32_lineGetID>("lineGetID", 0, 24),
    row<void, tapi32_lineMakeCall>("lineMakeCall", 0, 20),
    row<void, tapi32_lineAnswer>("lineAnswer", 0, 12),
    row<void, tapi32_lineDrop>("lineDrop", 0, 12),
    row<void, tapi32_lineDeallocateCall>("lineDeallocateCall", 0, 4),
    row<void, tapi32_lineGetCallStatus>("lineGetCallStatus", 0, 8),
    row<void, tapi32_lineTranslateAddress>("lineTranslateAddress", 0, 28),
};

} // namespace

DllExports create_tapi32_thunks() {
    DllExports exports;
    append_rows(exports, kTapi32Exports);
    return exports;
}

} // namespace vitreo::winapi::tapi32
