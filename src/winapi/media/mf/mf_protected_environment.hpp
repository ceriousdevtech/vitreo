// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_protected_environment.hpp
/// @brief mf.dll MFRequireProtectedEnvironment.
///
/// Contract sources: Learn MFRequireProtectedEnvironment (mfidl.h: S_OK
/// when "any of the stream descriptors in the presentation have the
/// MF_SD_PROTECTED attribute with the value TRUE", else S_FALSE),
/// MF_SD_PROTECTED (UINT32); and the winoracle recording
/// mf_m6_session_probe{64,32}.expected section == Small exports:
///  - MFRequireProtectedEnvironment(NULL) faults (exception c0000005); a
///    deselected stream counts; any non-zero UINT32 counts; the attribute
///    on the presentation descriptor itself, or stored as UINT64, does not.
///

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mf {

/// MFRequireProtectedEnvironment(IMFPresentationDescriptor*): reads any
/// descriptor (Vitreo's or the guest's) through its vtable.
[[nodiscard]] u32 mf_require_protected_environment(MfPlatManager& mgr, Marshaler& m, GuestAddr pd);

}  // namespace vitreo::winapi::mf
