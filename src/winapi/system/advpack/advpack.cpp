// SPDX-License-Identifier: LGPL-2.1-only
/// @file advpack.cpp
/// @brief advpack.dll exports. See advpack.hpp for scope.

#include "winapi/system/advpack/advpack.hpp"
#include "winapi/common/elevation.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"

#include <memory>

namespace vitreo::winapi::inline advpack {

namespace {

/// What the advpack exports read: the elevation state passed to
/// create_advpack_thunks (may be null), captured by value as before.
struct AdvpackCtx {
    const GuestElevationState* elevation;
};

// BOOL WINAPI IsNTAdmin(DWORD dwReserved, DWORD* lpdwReserved)
//
// advpub.h (Windows SDK). Both parameters are reserved and unused. TRUE
// when the calling process's token holds the Administrators group
// enabled, i.e. the process is elevated; a UAC-filtered token is not an
// administrator. Measured (tests/winapi/advpack/oracle/isnt_probe.c):
// same answer as shell32!IsUserAnAdmin, the last error and
// *lpdwReserved are left untouched. 2 args, stdcall.
void advpack_IsNTAdmin(Marshaler& m, AdvpackCtx& c) {
    (void)m.arg(0);
    (void)m.arg(1);
    const bool admin = c.elevation != nullptr && c.elevation->is_elevated();
    VITREO_TRACE("[advpack] IsNTAdmin -> %s\n", admin ? "TRUE" : "FALSE");
    m.set_return(admin ? 1u : 0u);
}

constexpr ExportRow<AdvpackCtx> kAdvpackExports[] = {
    row<AdvpackCtx, advpack_IsNTAdmin>("IsNTAdmin", 43, 8),
};

}  // namespace

DllExports create_advpack_thunks(const GuestElevationState* elevation) {
    DllExports exports;

    append_rows(exports, kAdvpackExports,
                std::make_shared<AdvpackCtx>(AdvpackCtx{elevation}));

    return exports;
}

} // namespace vitreo::winapi::advpack
