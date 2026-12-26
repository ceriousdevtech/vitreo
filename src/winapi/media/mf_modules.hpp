// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file mf_modules.hpp
/// @brief Every Media Foundation DLL's export table, for both states of the
/// gate. Production (register_all_dlls) and the M7 tests call the same
/// function, so the tests prove the production wiring.
///
/// ws8 == false (VITREO_WS8=0, the kill switch): exactly the tables of
/// create_mfplat_thunks, create_mfreadwrite_thunks, create_evr_thunks,
/// create_msmpeg2vdec_thunks and create_dxva2_thunks (no mf.dll, none of
/// the server DLLs M7 adds): today's refusals.
///
/// ws8 == true: each live table with the staged tables of every milestone
/// applied by name (M1, M2, M4, M5, M6), the gate-on MFStartup / MFShutdown,
/// mf.dll again, and DllGetClassObject of every in-process server from
/// mf_inproc_classes().

#include "winapi/core/thunk_registry.hpp"

#include <string>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline media {

struct MfModule {
    std::string dll;
    DllExports exports;
};

[[nodiscard]] std::vector<MfModule> create_media_foundation_modules(MfPlatManager& mgr, bool ws8);

/// Replaces every entry of @p into whose name an entry of @p from has, and
/// appends the rest of @p from: by name, @p from wins, no duplicate left
/// (a later duplicate would win the export lookup, mfplat.cpp).
void replace_exports(DllExports& into, DllExports&& from);

[[nodiscard]] bool has_duplicate_exports(const DllExports& e);

}  // namespace vitreo::winapi::media
