/// @file mswsock.cpp
/// @brief Implementation of mswsock.dll exports

#include "mswsock.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/networking/ws2_32/ws2_32.hpp"

namespace vitreo::winapi::inline mswsock {

// =============================================================================
// Win32 Thunk Implementations
// =============================================================================

static void impl_GetSocketErrorMessageW(Marshaler& m,
                                         MswsockManager& /*mgr*/) {
    VITREO_TRACE("[mswsock] GetSocketErrorMessageW stub → 0\n");
    m.set_return(0);
}

// =============================================================================
// Export Table Factory
// =============================================================================

namespace {

// GetSocketErrorMessageW (stdcall, stdcall_bytes=0 for stub)
constexpr ExportRow<MswsockManager> kMswsockExports[] = {
    row<MswsockManager, impl_GetSocketErrorMessageW>("GetSocketErrorMessageW", 1, 0),
};

// AcceptEx / GetAcceptExSockaddrs -- same bodies as ws2_32. Callers
// delay-load these from mswsock by name; WSAIoctl returns the ws2_32
// copies. Sharing the implementation keeps both paths consistent.
constexpr ExportRow<Ws2Manager> kMswsockWs2Exports[] = {
    row<Ws2Manager, ws2_AcceptEx>("AcceptEx", 0, 32),
    row<Ws2Manager, ws2_GetAcceptExSockaddrs>("GetAcceptExSockaddrs", 0, 32),
    // TransmitFile (mswsock.h; x86 stdcall 28 bytes).
    row<Ws2Manager, ws2_TransmitFile>("TransmitFile", 0, 28),
};

}  // namespace

DllExports create_mswsock_thunks(MswsockManager& mgr, Ws2Manager& ws2) {
    DllExports exports;
    exports.entries.reserve(3);

    append_rows(exports, kMswsockExports, mgr);
    append_rows(exports, kMswsockWs2Exports, ws2);

    return exports;
}

} // namespace vitreo::winapi::mswsock
