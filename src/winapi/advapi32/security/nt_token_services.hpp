// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file nt_token_services.hpp
/// @brief The NT token system services (NtOpenProcessToken(Ex),
///        NtOpenThreadToken(Ex), NtQueryInformationToken,
///        NtAdjustPrivilegesToken, NtAdjustGroupsToken,
///        NtSetInformationToken, NtDuplicateToken) over the one token model
///        SecurityStubs keeps for advapi32, plus advapi32!AdjustTokenGroups.
///
/// Contract: Learn (NtOpenProcessToken, NtOpenThreadTokenEx,
/// NtQueryInformationToken, NtAdjustPrivilegesToken, NtAdjustGroupsToken,
/// NtSetInformationToken, NtDuplicateToken, AdjustTokenGroups) and
/// tools/oracle_probe/nt_token_probe.c (x64 / x86, limited / elevated).

#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"

namespace vitreo::winapi::inline advapi32 {

class SecurityStubs;

void nt_open_process_token(Marshaler& m, SecurityStubs& stubs, bool ex);
void nt_open_thread_token(Marshaler& m, SecurityStubs& stubs, bool ex);
void nt_query_information_token(Marshaler& m, SecurityStubs& stubs);
void nt_adjust_privileges_token(Marshaler& m, SecurityStubs& stubs);
void nt_adjust_groups_token(Marshaler& m, SecurityStubs& stubs);
void nt_set_information_token(Marshaler& m, SecurityStubs& stubs);
void nt_duplicate_token(Marshaler& m, SecurityStubs& stubs);

/// The advapi32 handlers the NT services share (token_exports.cpp,
/// set_token_information_exports.cpp): same argument order as the service.
void call_get_token_information(Marshaler& m, SecurityStubs& stubs);
void call_adjust_token_privileges(Marshaler& m, SecurityStubs& stubs);
void call_set_token_information(Marshaler& m, SecurityStubs& stubs);

/// Register advapi32!AdjustTokenGroups (appended; see security_registration).
void add_adjust_token_groups_export(DllExports& exports, SecurityStubs& stubs);

} // namespace vitreo::winapi::advapi32
