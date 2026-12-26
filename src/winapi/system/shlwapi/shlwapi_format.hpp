#pragma once

#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline shlwapi {

/// Appends StrFormatByteSize{W,A,64A,Ex}, StrFormatKBSize{W,A},
/// StrRetToStr{W,A}, StrRetToBuf{W,A} and SHCopyKey{W,A} to the SHLWAPI
/// exports. Behaviour Learn leaves open is measured by
/// tools/oracle_probe/shlwapi_format_path_probe.c.
/// @param com CoTaskMemAlloc / CoTaskMemFree for StrRetToStr / StrRetToBuf
///        (E_OUTOFMEMORY / no free without one).
/// @param registry The registry SHCopyKey copies with (ERROR_INVALID_HANDLE
///        without one).
void add_shlwapi_format_exports(DllExports& exports, ComCoreManager* com, RegistryThunks* registry);

} // namespace vitreo::winapi::shlwapi
