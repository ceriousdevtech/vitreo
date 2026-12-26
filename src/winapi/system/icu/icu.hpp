// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file icu.hpp
/// @brief Windows' in-box ICU: icu.dll and its icuuc.dll / icuin.dll
///        forwarders, over Microsoft's own ICU 72 build.
///
/// Windows 10 1903+ ships ICU as icu.dll (the combined common + i18n library,
/// unversioned `u_*` / `ucol_*` names; Learn "International Components for
/// Unicode (ICU)") plus icuuc.dll and icuin.dll, whose every export forwards
/// to `icu.<name>`. Vitreo does not reimplement ICU. Its icu.dll publishes
/// Windows' 1059 export names and ordinals (measured on winoracle:
/// tools/oracle_probe/icu_exports/) and forwards 1053 of them to
/// Microsoft's NuGet ICU build, whose icuuc72.dll / icuin72.dll export the
/// same functions as `<name>_72`; those DLLs and icudt72.dll (the data) are
/// fetched on demand from nuget.org (ntdll/loader/inbox_components). The
/// other six names are Windows additions that no SDK header declares; see
/// icu.cpp for what is known of them and what Vitreo does.
///
/// icuuc.dll and icuin.dll are, as on Windows, export forwarders to icu.dll
/// with Windows' names and ordinals.

#include "winapi/core/thunk_registry.hpp"

namespace vitreo::winapi::inline icu {

/// icu.dll: 1053 forwarders to icuuc72 / icuin72 plus the six Windows-only
/// exports.
DllExports create_icu_exports();

/// icuuc.dll: 542 forwarders to icu.dll.
DllExports create_icuuc_exports();

/// icuin.dll: 416 forwarders to icu.dll.
DllExports create_icuin_exports();

}  // namespace vitreo::winapi::icu
