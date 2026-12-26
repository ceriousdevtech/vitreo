// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file host_user_name.hpp
/// @brief The guest's account name, taken from the Mac user running Vitreo.
///
/// The capsule has one local account (advapi32 SecurityStubs::synthetic_sid).
/// Its name is the short name of the Mac user the process runs as
/// (getpwuid(getuid())->pw_name, what `id -un` prints), so GetUserName,
/// LookupAccountSid, whoami and %USERNAME% all name the person at the Mac.
///
/// A Windows account name is at most 20 characters, does not end in a
/// period, and holds no characters 1-31 and none of " / \ [ ] : | < > + = ;
/// ? * , (Microsoft Learn USER_INFO_0 / USER_INFO_1, Remarks). Any such byte
/// in the Mac name, and any non-ASCII byte, becomes '_', so the name is ASCII
/// and identical in the A and W forms.

#include <string>
#include <string_view>

namespace vitreo::platform {

/// A Windows account name's limit (Learn USER_INFO_0, usri0_name).
inline constexpr std::size_t kMaxAccountNameLength = 20;

/// The account name a Mac user name maps to: disallowed and non-ASCII bytes
/// become '_', the result is cut to 20 characters, then trailing periods are
/// dropped. An empty result is "User".
[[nodiscard]] std::string windows_account_name_from_host(std::string_view host_name);

/// The guest account name for the Mac user this process runs as. The uid
/// never changes in a process, so the lookup is made once.
[[nodiscard]] const std::string& host_user_name();

}  // namespace vitreo::platform
