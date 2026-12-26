// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
#include "winapi/core/thunk_registry.hpp"

namespace vitreo::winapi::inline win32u {

/// win32u.dll: the win32k system-service stubs and the DLL's ordinary
/// function exports, for the guest's bitness. The synthetic image gives each
/// service a stub and a number (module_helpers.cpp); the services themselves
/// are not implemented: every one fails where it is called, with a one-time
/// UNIMPLEMENTED line (win32u.cpp).
DllExports create_win32u_thunks(bool guest_is_64bit);

/// What an unimplemented win32u export returns: STATUS_NOT_IMPLEMENTED for
/// the families whose services return NTSTATUS, 0 (FALSE / NULL / no items)
/// for NtUser* and the GDI services.
[[nodiscard]] u32 win32u_unimplemented_result(std::string_view name);

}  // namespace vitreo::winapi::win32u
