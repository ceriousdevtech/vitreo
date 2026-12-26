// SPDX-License-Identifier: LGPL-2.1-only

/// @file adjusttokenprivileges.cpp
/// @brief AdjustTokenPrivileges and the token handle close hooks.
///
/// Privilege adjustment on an access token, the default process token
/// privilege set, and the hooks that keep token and thread-token state in step
/// when a token or thread handle closes or a thread handle is duplicated.

#include "winapi/advapi32/security/security.hpp"
#include "winapi/advapi32/security/security_internal.hpp"
#include "winapi/common/elevation.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "capsule/vfs/vfs.hpp"
#include "ipc/ipc_gate.hpp"

#include <algorithm>
#include <cstdio>
#include <cctype>
#include <cwctype>
#include <cstring>
#include <stdlib.h> // arc4random_buf
#include <unistd.h>
#include <pwd.h>
#include <cerrno>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <set>
#include <variant>
#include <CommonCrypto/CommonDigest.h>

#ifdef __APPLE__
#include <os/log.h>
#include <sys/xattr.h>
#endif

namespace vitreo::winapi::inline advapi32 {

// =============================================================================
// AdjustTokenPrivileges
// =============================================================================

bool SecurityStubs::adjust_token_privileges(
    Handle token, bool disable_all,
    const std::vector<TokenPrivilege>& requested,
    bool& all_assigned) {
    all_assigned = true;
    if (!is_token_handle(token)) return false;

    std::lock_guard lock(m_token_mutex);
    const auto found = m_token_states.find(token);
    if (found == m_token_states.end()) return false;
    auto& privileges = found->second->privileges;
    if (disable_all) {
        for (auto& privilege : privileges) {
            privilege.attributes &= ~0x02u; // SE_PRIVILEGE_ENABLED
        }
        return true;
    }

    for (const auto& requested_privilege : requested) {
        const auto privilege = std::find_if(
            privileges.begin(), privileges.end(),
            [&requested_privilege](const TokenPrivilege& candidate) {
                return candidate.luid == requested_privilege.luid;
            });
        if (privilege == privileges.end()) {
            all_assigned = false;
            continue;
        }
        if ((requested_privilege.attributes & 0x04u) != 0) {
            privileges.erase(privilege); // SE_PRIVILEGE_REMOVED
            continue;
        }
        privilege->attributes =
            (privilege->attributes & ~0x02u) |
            (requested_privilege.attributes & 0x02u);
    }
    return true;
}

std::vector<SecurityStubs::TokenPrivilege>
SecurityStubs::default_process_token_privileges(bool elevated) {
    // tools/oracle_probe/nt_token_probe class 3 (Windows 11, x86 = x64): a
    // limited token holds five privileges, an elevated one 24; only
    // SeChangeNotify (and, elevated, SeImpersonate and SeCreateGlobal) start
    // enabled.
    constexpr u32 kEnabled = 0x3u; // ENABLED | ENABLED_BY_DEFAULT
    if (!elevated) {
        return {{19u, 0u}, {23u, kEnabled}, {25u, 0u}, {33u, 0u}, {34u, 0u}};
    }
    return {
        {5u, 0u},  {8u, 0u},  {9u, 0u},  {10u, 0u}, {11u, 0u}, {12u, 0u},
        {13u, 0u}, {14u, 0u}, {15u, 0u}, {17u, 0u}, {18u, 0u}, {19u, 0u},
        {20u, 0u}, {22u, 0u}, {23u, kEnabled}, {24u, 0u}, {25u, 0u},
        {28u, 0u}, {29u, kEnabled}, {30u, kEnabled}, {33u, 0u}, {34u, 0u},
        {35u, 0u}, {36u, 0u},
    };
}

bool SecurityStubs::describe_privilege_adjustment(
    Handle token, bool disable_all,
    const std::vector<TokenPrivilege>& requested,
    std::vector<TokenPrivilege>& previous_out,
    bool& all_assigned) const {
    previous_out.clear();
    all_assigned = true;
    if (!is_token_handle(token)) return false;

    std::lock_guard lock(m_token_mutex);
    const auto found = m_token_states.find(token);
    if (found == m_token_states.end()) return false;
    const auto& privileges = found->second->privileges;
    if (disable_all) {
        for (const auto& privilege : privileges) {
            if ((privilege.attributes & 0x02u) != 0) {
                previous_out.push_back(privilege);
            }
        }
        return true;
    }
    for (const auto& requested_privilege : requested) {
        const auto privilege = std::find_if(
            privileges.begin(), privileges.end(),
            [&requested_privilege](const TokenPrivilege& candidate) {
                return candidate.luid == requested_privilege.luid;
            });
        if (privilege == privileges.end()) {
            all_assigned = false;
            continue;
        }
        // Learn: removed privileges are not listed in PreviousState.
        if ((requested_privilege.attributes & 0x04u) != 0) continue;
        const u32 next_attributes =
            (privilege->attributes & ~0x02u) |
            (requested_privilege.attributes & 0x02u);
        if (next_attributes != privilege->attributes) {
            previous_out.push_back(*privilege);
        }
    }
    return true;
}

bool SecurityStubs::on_handle_close(Handle token) {
    std::lock_guard lock(m_token_mutex);
    m_token_states.erase(token);
    return true;
}

void SecurityStubs::on_thread_handle_close(Handle thread) {
    std::lock_guard lock(m_token_mutex);
    m_thread_token_states.erase(thread_token_key(thread));
}

void SecurityStubs::duplicate_thread_token_association(
    Handle source, Handle duplicate) {
    std::lock_guard lock(m_token_mutex);
    const auto found = m_thread_token_states.find(thread_token_key(source));
    if (found != m_thread_token_states.end()) {
        m_thread_token_states[thread_token_key(duplicate)] = found->second;
    }
}

} // namespace vitreo::winapi::advapi32
