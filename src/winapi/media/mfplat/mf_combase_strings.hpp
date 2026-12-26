// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_combase_strings.hpp
/// @brief The HSTRING services of the Windows Runtime media properties
/// (MfPlatServices::create_hstring / read_hstring / delete_hstring) over
/// combase's own exports, called on the calling guest thread:
/// WindowsCreateString(sourceString, length, string),
/// WindowsGetStringRawBuffer(string, length) and WindowsDeleteString(string)
/// (Learn, winstring.h). The text and the out cells live in task memory
/// (MfPlatServices::task_alloc) for the length of one call.
///
/// Production (app/cli) and the tests install the same function; only the
/// way an export is reached differs (a guest call through the thunk
/// registry, or the CombaseManager handler in ctest).

#pragma once

#include "winapi/media/mfplat/mf_services.hpp"

#include <functional>
#include <vector>

namespace vitreo::winapi::inline mfplat {

/// Calls @p name of @p dll with @p args on the calling guest thread; writes
/// RAX (EAX on x86) to @p ret. False when the export is not registered.
using MfGuestExportCall =
    std::function<bool(const char* dll, const char* name, const std::vector<u64>& args, u64& ret)>;

/// Sets @p s's create_hstring / read_hstring / delete_hstring to combase's
/// exports through @p call. Uses the task allocator already in @p s.
void install_combase_hstring_services(MfPlatServices& s, MfGuestExportCall call);

}  // namespace vitreo::winapi::mfplat
