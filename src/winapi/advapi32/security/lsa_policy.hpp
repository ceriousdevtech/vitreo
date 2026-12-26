// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file lsa_policy.hpp
/// @brief The local LSA policy exports (lsa_policy.cpp).

#include "winapi/core/export_table.hpp"

#include <functional>
#include <string>

namespace vitreo::winapi::inline advapi32 {

class SecurityStubs;

/// LsaOpenPolicy, LsaClose, LsaFreeMemory and LsaQueryInformationPolicy.
/// @p computer_name supplies the account-domain name (GetComputerName's).
void add_lsa_policy_exports(DllExports& exports, SecurityStubs& stubs,
                            std::function<std::string()> computer_name);

}  // namespace vitreo::winapi::advapi32
