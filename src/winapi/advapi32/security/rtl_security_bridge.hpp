// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file rtl_security_bridge.hpp
/// @brief The advapi32 security-descriptor / ACL handlers the ntdll Rtl
///        forms share (same argument order; BOOL + last error there,
///        NTSTATUS in the Rtl form).

#include "winapi/core/marshaler.hpp"

namespace vitreo::winapi::inline advapi32 {

void call_initialize_security_descriptor(Marshaler& m);
void call_initialize_acl(Marshaler& m);
void call_add_access_allowed_ace(Marshaler& m);
void call_add_access_allowed_ace_ex(Marshaler& m);
void call_add_access_denied_ace(Marshaler& m);
void call_add_access_denied_ace_ex(Marshaler& m);
void call_set_security_descriptor_control(Marshaler& m);
void call_make_self_relative_sd(Marshaler& m);

} // namespace vitreo::winapi::advapi32
