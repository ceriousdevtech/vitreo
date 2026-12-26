// SPDX-License-Identifier: LGPL-2.1-only
/// @file profile_environment.cpp
/// @brief userenv profile environment blocks and %VAR% expansion against them.

#include "winapi/system/userenv/profile_environment.hpp"
#include "capsule/env/env_store.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "vitreo/case_fold.hpp"

#include <algorithm>
#include <cctype>

namespace vitreo::winapi::inline userenv {

namespace {

// The variables a logon block carries (machine environment plus the user's
// profile variables). Anything else in the capsule environment is a
// per-process addition and stays out of a bInherit=FALSE block.
constexpr std::string_view kSystemAndProfile[] = {
    "ALLUSERSPROFILE", "APPDATA", "CommonProgramFiles",
    "CommonProgramFiles(x86)", "CommonProgramW6432",
    "COMPUTERNAME", "ComSpec", "DriverData", "HOMEDRIVE",
    "HOMEPATH", "LOCALAPPDATA", "LOGONSERVER",
    "NUMBER_OF_PROCESSORS", "OS", "Path", "PATHEXT",
    "PROCESSOR_ARCHITECTURE", "PROCESSOR_IDENTIFIER",
    "PROCESSOR_LEVEL", "PROCESSOR_REVISION", "ProgramData",
    "ProgramFiles", "ProgramFiles(x86)", "ProgramW6432",
    "PSModulePath", "PUBLIC", "SystemDrive", "SystemRoot",
    "TEMP", "TMP", "USERDOMAIN", "USERDOMAIN_ROAMINGPROFILE",
    "USERNAME", "USERPROFILE", "windir"};

// Present in a user's block, absent from the NULL-token block (probe
// "block null" vs "block proc").
constexpr std::string_view kUserOnly[] = {
    "APPDATA", "HOMEDRIVE", "HOMEPATH", "LOCALAPPDATA", "LOGONSERVER",
    "OneDrive", "USERDOMAIN", "USERDOMAIN_ROAMINGPROFILE"};

template <usize N>
bool in_list(const std::string_view (&list)[N], std::string_view name) {
    return std::any_of(std::begin(list), std::end(list),
                       [&](std::string_view entry) {
                           return ascii_iequals(entry, name);
                       });
}

} // namespace

std::optional<std::string> find_environment_variable(
    const EnvironmentVariables& block, std::string_view name) {
    for (const auto& [key, value] : block) {
        if (ascii_iequals(key, name)) return value;
    }
    return std::nullopt;
}

EnvironmentVariables profile_environment_block(const EnvironmentManager& env,
                                               ProfileEnvironment who) {
    EnvironmentVariables block;
    for (auto& entry : env.get_all_variables_as_named()) {
        if (!in_list(kSystemAndProfile, entry.first)) continue;
        if (who == ProfileEnvironment::System && in_list(kUserOnly, entry.first))
            continue;
        block.push_back(std::move(entry));
    }
    if (who == ProfileEnvironment::User) return block;

    // The system block is the LocalSystem logon over the Default profile:
    // USERNAME=SYSTEM, USERPROFILE=<SystemDrive>\Users\Default and the
    // machine TEMP/TMP of %SystemRoot%\TEMP.
    const std::string drive =
        find_environment_variable(block, "SystemDrive").value_or("C:");
    const std::string root =
        find_environment_variable(block, "SystemRoot").value_or(drive + "\\Windows");
    for (auto& [key, value] : block) {
        if (ascii_iequals(key, "USERNAME")) value = "SYSTEM";
        else if (ascii_iequals(key, "USERPROFILE")) value = drive + "\\Users\\Default";
        else if (ascii_iequals(key, "TEMP") || ascii_iequals(key, "TMP"))
            value = root + "\\TEMP";
    }
    return block;
}

void impl_ExpandEnvironmentStringsForUser(Marshaler& m,
                                          const EnvironmentManager& env,
                                          const SecurityStubs& security,
                                          const HandleTable& handles,
                                          bool wide) {
    constexpr u32 kTokenImpersonate = 0x0004;
    const u64 token = m.arg(0);
    const GuestAddr src = m.arg_ptr(1);
    const GuestAddr dest = m.arg_ptr(2);
    const u32 size = m.arg32(3);
    if (token != 0 && !security.is_token_handle(static_cast<Handle>(token))) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    auto input = wide ? m.read_wide_string(src) : m.read_ansi_string(src);
    if (input.is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    const auto block = profile_environment_block(
        env, token == 0 ? ProfileEnvironment::System : ProfileEnvironment::User);
    const std::string expanded = expand_environment_percent_tokens(
        input.value(), [&block](std::string_view name) {
            return find_environment_variable(block, name);
        });
    const bool impersonable =
        token == 0 ||
        (handles.get_type(static_cast<Handle>(token)) == HandleType::Token &&
         (handles.get_access(static_cast<Handle>(token)) & kTokenImpersonate) != 0);
    if (wide) {
        const std::vector<u16> units = utf8_to_utf16(expanded);
        const u32 needed = static_cast<u32>(units.size()) + 1;
        if (size < needed) {
            for (u32 i = 0; dest != 0 && i + 1 < size; ++i)
                (void)m.write_u16(dest + i * 2, units[i]);
            set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
            m.set_return(0);
            return;
        }
        for (u32 i = 0; i < units.size(); ++i)
            (void)m.write_u16(dest + i * 2, units[i]);
        (void)m.write_u16(dest + (needed - 1) * 2, 0);
        m.set_return(1);
    } else {
        const std::string ansi = utf8_to_acp(expanded);
        const u32 needed = static_cast<u32>(ansi.size()) + 1;
        if (size < needed) {
            set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
            m.set_return(0);
            return;
        }
        for (u32 i = 0; i < ansi.size(); ++i)
            (void)m.write_u8(dest + i, static_cast<u8>(ansi[i]));
        (void)m.write_u8(dest + needed - 1, 0);
        m.set_return(needed);
    }
    set_last_error(impersonable ? error_codes::ERROR_ENVVAR_NOT_FOUND
                                : error_codes::ERROR_ACCESS_DENIED);
}

// Windows x86 and x64 agree on the required count, the NUL-terminated
// truncated prefix, and ERROR_INVALID_HANDLE for a token lacking TOKEN_QUERY.
void impl_GetUserProfileDirectoryW(Marshaler& m, const SecurityStubs& security) {
    constexpr u32 TOKEN_QUERY = 0x0008;
    const auto token = static_cast<Handle>(m.arg(0));
    const auto buffer = m.arg_ptr(1);
    const auto size = m.arg_ptr(2);
    const auto fail = [&](u32 error) {
        set_last_error(error);
        m.set_return(0);
    };
    if (!security.is_token_handle(token) ||
        (security.is_real_token_handle(token) && !security.token_has_access(token, TOKEN_QUERY))) {
        return fail(error_codes::ERROR_INVALID_HANDLE);
    }
    const auto capacity = m.read_u32(size);
    if (capacity.is_err()) return fail(error_codes::ERROR_NOACCESS);

    // A process can change its own environment independently of its profile.
    static const auto profile = [] {
        capsule::EnvStore defaults;
        defaults.init_defaults();
        return defaults.get(L"USERPROFILE");
    }();
    if (!profile) return fail(error_codes::ERROR_FILE_NOT_FOUND);
    const auto needed = static_cast<u32>(profile->size() + 1);
    if (buffer && capacity.value() != 0) {
        const u32 count = std::min(capacity.value(), needed) - 1;
        for (u32 i = 0; i < count; ++i) {
            if (m.write_u16(buffer + 2 * i, static_cast<u16>((*profile)[i])).is_err()) {
                return fail(error_codes::ERROR_NOACCESS);
            }
        }
        if (m.write_u16(buffer + 2 * count, 0).is_err()) {
            return fail(error_codes::ERROR_NOACCESS);
        }
    }
    if (m.write_u32(size, needed).is_err()) return fail(error_codes::ERROR_NOACCESS);
    if (!buffer || capacity.value() < needed) return fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(1);
}

} // namespace vitreo::winapi::userenv
