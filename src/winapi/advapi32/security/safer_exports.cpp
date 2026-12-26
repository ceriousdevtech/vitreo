// SPDX-License-Identifier: LGPL-2.1-only
/// @file safer_exports.cpp
/// @brief advapi32 Software Restriction Policies (winsafer.h): SaferCreateLevel,
///        SaferCloseLevel, SaferGetLevelInformation, SaferComputeTokenFromLevel,
///        SaferGetPolicyInformation, SaferIdentifyLevel,
///        SaferiIsExecutableFileType, and the policy writers.
///
/// Contract: Learn (winsafer.h functions, SAFER_LEVELID_*, SAFER_TOKEN_*)
/// and tools/oracle_probe/advapi_safer/capi_default_safer_probe{32,64}.expected
/// (Windows 11, elevated; x86 = x64):
///  * SaferCreateLevel: scope MACHINE (1) or USER (2), else
///    ERROR_INVALID_PARAMETER; one of the five SAFER_LEVELID_* values, else
///    ERROR_NOT_FOUND; OpenFlags 0 or SAFER_LEVEL_OPEN, anything else
///    ERROR_INVALID_FUNCTION; a NULL out pointer ERROR_NOACCESS; lpReserved is
///    ignored; success leaves the last error alone.
///  * SaferCloseLevel of anything but a live level: ERROR_INVALID_HANDLE.
///  * SaferGetLevelInformation: LevelId (1), Scope (2), FriendlyName (3) and
///    Description (4) (UTF-16 with the terminator), Builtin (5, TRUE); other
///    classes ERROR_INVALID_PARAMETER; a short buffer
///    ERROR_INSUFFICIENT_BUFFER with the size.
///  * SaferComputeTokenFromLevel (NULL InAccessToken: the thread's token,
///    else the process token): DISALLOWED fails ERROR_ACCESS_DISABLED_BY_POLICY;
///    every other level makes a primary token with SeChangeNotify as its only
///    privilege, the user as owner and two default-DACL ACEs added
///    ((A;OICI;GA;;;user), and (A;OICI;GA;;;RC) when restricted):
///    NORMALUSER makes BUILTIN\Administrators deny-only; CONSTRAINED also
///    restricts to every enabled group but Administrators plus RESTRICTED;
///    UNTRUSTED makes every group deny-only except Everyone, Users,
///    Authenticated Users and the label, restricted to RESTRICTED, Everyone,
///    INTERACTIVE, Authenticated Users and Users. FULLYTRUSTED is the input
///    token with the user ACE added to its default DACL, and NULL with
///    SAFER_TOKEN_NULL_IF_EQUAL. SAFER_TOKEN_WANT_FLAGS returns 0x3000000
///    (UNTRUSTED), 0x4000000 (CONSTRAINED) or 0 in *lpReserved. A successful
///    call leaves ERROR_ACCESS_DENIED as the last error. NULL level:
///    ERROR_INVALID_HANDLE; NULL out pointer: ERROR_NOACCESS; COMPARE_ONLY
///    without an input token: ERROR_INVALID_PARAMETER.
///  * SaferGetPolicyInformation (no Software Restriction Policy configured):
///    level list {DISALLOWED, NORMALUSER, FULLYTRUSTED}, transparent
///    enforcement 0, default level FULLYTRUSTED, evaluate user scope 1, scope
///    flags 0, default level flags 0, Authenticode off; other classes
///    ERROR_INVALID_PARAMETER.
///  * SaferIdentifyLevel: the default level (FULLYTRUSTED), last error
///    ERROR_MORE_DATA.
///  * SaferiIsExecutableFileType: the default designated file types of
///    Software Restriction Policies; with bFromShellExecute, EXE is left out.
///
/// Not modelled (UNIMPLEMENTED, ERROR_CALL_NOT_IMPLEMENTED): writing levels
/// or policy (SaferSetLevelInformation, SaferSetPolicyInformation),
/// SaferRecordEventLogEntry, COMPARE_ONLY with an input token, and the
/// TokenElevation of an UNTRUSTED token (Windows reports it not elevated).

#include "winapi/advapi32/security/security.hpp"
#include "winapi/advapi32/security/security_exports.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <cctype>
#include <optional>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

namespace vitreo::winapi::advapi32 {

namespace {

constexpr u32 kDisallowed = 0x0, kUntrusted = 0x1000, kConstrained = 0x10000, kNormalUser = 0x20000,
              kFullyTrusted = 0x40000;
constexpr u32 SAFER_TOKEN_NULL_IF_EQUAL = 1, SAFER_TOKEN_COMPARE_ONLY = 2, SAFER_TOKEN_MAKE_INERT = 4,
              SAFER_TOKEN_WANT_FLAGS = 8;
constexpr u32 ERROR_INVALID_FUNCTION = 1, ERROR_NOACCESS = 998, ERROR_NOT_FOUND = 1168,
              ERROR_ACCESS_DISABLED_BY_POLICY = 1260, ERROR_INSUFFICIENT_BUFFER = 122;

std::vector<u8> sid_of(u8 authority, std::initializer_list<u32> subs) {
    std::vector<u8> sid(8 + subs.size() * 4, 0);
    sid[0] = 1;
    sid[1] = static_cast<u8>(subs.size());
    sid[7] = authority;
    usize at = 8;
    for (u32 v : subs) {
        std::memcpy(sid.data() + at, &v, 4);
        at += 4;
    }
    return sid;
}

struct Level {
    u32 scope;
    u32 id;
};

struct SaferState {
    std::mutex mutex;
    std::map<u64, Level> levels;
    u64 next = 0x5AFE0010;
};
SaferState& safer() {
    static SaferState s;
    return s;
}

bool known_level(u32 id) {
    return id == kDisallowed || id == kUntrusted || id == kConstrained || id == kNormalUser || id == kFullyTrusted;
}

u64 new_level(u32 scope, u32 id) {
    SaferState& s = safer();
    std::lock_guard lock(s.mutex);
    const u64 h = s.next;
    s.next += 0x10;
    s.levels[h] = Level{scope, id};
    return h;
}

std::optional<Level> find_level(u64 h) {
    SaferState& s = safer();
    std::lock_guard lock(s.mutex);
    auto it = s.levels.find(h);
    if (it == s.levels.end()) return std::nullopt;
    return it->second;
}

const char16_t* friendly_name(u32 id) {
    switch (id) {
        case kDisallowed: return u"Disallowed";
        case kUntrusted: return u"Untrusted";
        case kConstrained: return u"Restricted";
        case kNormalUser: return u"Basic User";
        default: return u"Unrestricted";
    }
}

const char16_t* description(u32 id) {
    switch (id) {
        case kDisallowed: return u"Software will not run, regardless of the access rights of the user.";
        case kUntrusted:
            return u"Allows programs to execute with only access to resources granted to open well-known groups, "
                   u"blocking access Administrator privileges, and personally granted rights.";
        case kConstrained:
            return u"Software cannot access certain resources, such as cryptographic keys and credentials, "
                   u"regardless of the access rights of the user.";
        case kNormalUser:
            return u"Allows programs to execute as a user that does not have Administrator access rights, but can "
                   u"still access resources accessible by normal users.";
        default: return u"Software access rights are determined by the access rights of the user.";
    }
}

void unimplemented_once(std::atomic<bool>& flag, const char* what) {
    if (!flag.exchange(true)) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED advapi32!%s\n", what);
}

// BOOL SaferCreateLevel(DWORD dwScopeId, DWORD dwLevelId, DWORD OpenFlags,
//   SAFER_LEVEL_HANDLE*, LPVOID lpReserved) -- 20.
void advapi32_SaferCreateLevel(Marshaler& m) {
    const u32 scope = static_cast<u32>(m.arg(0));
    const u32 id = static_cast<u32>(m.arg(1));
    const u32 open_flags = static_cast<u32>(m.arg(2));
    const GuestAddr out = m.arg_ptr(3);
    const auto fail = [&](u32 e) { set_last_error(e); m.set_return(0); };
    if (scope != 1 && scope != 2) return fail(error_codes::ERROR_INVALID_PARAMETER);
    if (!known_level(id)) return fail(ERROR_NOT_FOUND);
    if (open_flags > 1) return fail(ERROR_INVALID_FUNCTION);
    if (out == 0) return fail(ERROR_NOACCESS);
    if (m.write_ptr(out, new_level(scope, id)).is_err()) return fail(ERROR_NOACCESS);
    m.set_return(1);
}

// BOOL SaferCloseLevel(SAFER_LEVEL_HANDLE) -- 4.
void advapi32_SaferCloseLevel(Marshaler& m) {
    const u64 h = m.arg_ptr(0);
    SaferState& s = safer();
    std::lock_guard lock(s.mutex);
    if (s.levels.erase(h) == 0) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

// BOOL SaferGetLevelInformation(SAFER_LEVEL_HANDLE, SAFER_OBJECT_INFO_CLASS,
//   LPVOID, DWORD, LPDWORD) -- 20.
void advapi32_SaferGetLevelInformation(Marshaler& m) {
    const u64 h = m.arg_ptr(0);
    const u32 cls = static_cast<u32>(m.arg(1));
    const GuestAddr buf = m.arg_ptr(2);
    const u32 size = static_cast<u32>(m.arg(3));
    const GuestAddr got = m.arg_ptr(4);
    const auto fail = [&](u32 e) { set_last_error(e); m.set_return(0); };
    const auto level = find_level(h);
    if (!level) return fail(error_codes::ERROR_INVALID_HANDLE);
    std::vector<u8> data;
    const auto dword = [&](u32 v) { data.resize(4); std::memcpy(data.data(), &v, 4); };
    const auto text = [&](const char16_t* t) {
        for (const char16_t* c = t;; ++c) {
            data.push_back(static_cast<u8>(*c));
            data.push_back(static_cast<u8>(*c >> 8));
            if (*c == 0) break;
        }
    };
    switch (cls) {
        case 1: dword(level->id); break;           // SaferObjectLevelId
        case 2: dword(level->scope); break;        // SaferObjectScopeId
        case 3: text(friendly_name(level->id)); break;
        case 4: text(description(level->id)); break;
        case 5: dword(1); break;                   // SaferObjectBuiltin
        default: return fail(error_codes::ERROR_INVALID_PARAMETER);
    }
    if (got != 0) (void)m.write_u32(got, static_cast<u32>(data.size()));
    if (buf == 0 || size < data.size()) return fail(ERROR_INSUFFICIENT_BUFFER);
    (void)m.memory().write_bytes(buf, reinterpret_cast<const Byte*>(data.data()), data.size());
    m.set_return(1);
}

// BOOL SaferComputeTokenFromLevel(SAFER_LEVEL_HANDLE, HANDLE InAccessToken,
//   PHANDLE OutAccessToken, DWORD dwFlags, LPVOID lpReserved) -- 20.
void advapi32_SaferComputeTokenFromLevel(Marshaler& m, SecurityStubs& stubs) {
    const u64 h = m.arg_ptr(0);
    const Handle in = static_cast<Handle>(m.arg(1));
    const GuestAddr out = m.arg_ptr(2);
    const u32 flags = static_cast<u32>(m.arg(3));
    const GuestAddr reserved = m.arg_ptr(4);
    const auto fail = [&](u32 e) { set_last_error(e); m.set_return(0); };
    const auto level = find_level(h);
    if (!level) return fail(error_codes::ERROR_INVALID_HANDLE);
    if ((flags & SAFER_TOKEN_COMPARE_ONLY) != 0) {
        if (in == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
        static std::atomic<bool> once{false};
        unimplemented_once(once, "SaferComputeTokenFromLevel: SAFER_TOKEN_COMPARE_ONLY");
        return fail(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
    }
    if (out == 0) return fail(ERROR_NOACCESS);
    if (level->id == kDisallowed) return fail(ERROR_ACCESS_DISABLED_BY_POLICY);
    Handle token = 0;
    const u32 error = stubs.compute_safer_token(in, level->id, (flags & SAFER_TOKEN_NULL_IF_EQUAL) != 0,
                                                (flags & SAFER_TOKEN_MAKE_INERT) != 0, token);
    if (error != 0) return fail(error);
    (void)m.write_ptr(out, token);
    if ((flags & SAFER_TOKEN_WANT_FLAGS) != 0 && reserved != 0) {
        const u32 result = level->id == kUntrusted ? 0x3000000u : level->id == kConstrained ? 0x4000000u : 0u;
        (void)m.write_u32(reserved, result);
    }
    set_last_error(error_codes::ERROR_ACCESS_DENIED);  // measured: left behind on success
    m.set_return(1);
}

// BOOL SaferGetPolicyInformation(DWORD dwScopeId, SAFER_POLICY_INFO_CLASS,
//   DWORD InfoBufferSize, PVOID InfoBuffer, PDWORD InfoBufferRetSize,
//   LPVOID lpReserved) -- 24.
void advapi32_SaferGetPolicyInformation(Marshaler& m) {
    const u32 scope = static_cast<u32>(m.arg(0));
    const u32 cls = static_cast<u32>(m.arg(1));
    const u32 size = static_cast<u32>(m.arg(2));
    const GuestAddr buf = m.arg_ptr(3);
    const GuestAddr got = m.arg_ptr(4);
    const auto fail = [&](u32 e) { set_last_error(e); m.set_return(0); };
    if (scope != 1 && scope != 2) return fail(error_codes::ERROR_INVALID_PARAMETER);
    std::vector<u32> words;
    switch (cls) {
        case 1: words = {kDisallowed, kNormalUser, kFullyTrusted}; break;  // SaferPolicyLevelList
        case 2: words = {0}; break;                                           // EnableTransparentEnforcement
        case 3: words = {kFullyTrusted}; break;                               // DefaultLevel
        case 4: words = {1}; break;                                           // EvaluateUserScope
        case 5: words = {0}; break;                                           // ScopeFlags
        case 6: words = {0}; break;                                           // DefaultLevelFlags
        case 7: words = {0}; break;                                           // AuthenticodeEnabled
        default: return fail(error_codes::ERROR_INVALID_PARAMETER);
    }
    const u32 need = static_cast<u32>(words.size() * 4);
    if (got != 0) (void)m.write_u32(got, need);
    if (buf == 0 || size < need) return fail(ERROR_INSUFFICIENT_BUFFER);
    for (usize i = 0; i < words.size(); ++i) (void)m.write_u32(buf + i * 4, words[i]);
    m.set_return(1);
}

// BOOL SaferIdentifyLevel(DWORD dwNumProperties, PSAFER_CODE_PROPERTIES,
//   SAFER_LEVEL_HANDLE*, LPVOID) -- 16. No rules are configured, so every
// piece of code gets the default level.
void advapi32_SaferIdentifyLevel(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(2);
    if (out == 0) {
        set_last_error(ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    (void)m.write_ptr(out, new_level(2, kFullyTrusted));
    set_last_error(error_codes::ERROR_MORE_DATA);  // measured
    m.set_return(1);
}

// BOOL SaferiIsExecutableFileType(LPCWSTR szFullPathname, BOOLEAN
//   bFromShellExecute) -- 8. The designated file types of Software
// Restriction Policies (Learn, the default list); ShellExecute callers do not
// count EXE.
void advapi32_SaferiIsExecutableFileType(Marshaler& m) {
    static constexpr const char* kTypes[] = {"ADE", "ADP", "BAS", "BAT", "CHM", "CMD", "COM", "CPL", "CRT", "EXE",
                                             "HLP", "HTA", "INF", "INS", "ISP", "LNK", "MDB", "MDE", "MSC", "MSI",
                                             "MSP", "MST", "OCX", "PCD", "PIF", "REG", "SCR", "SHS", "URL", "VB",
                                             "WSC"};
    auto path = m.read_wide_string(m.arg_ptr(0));
    const bool shell = (m.arg(1) & 0xFF) != 0;
    if (path.is_err()) {
        m.set_return(0);
        return;
    }
    const std::string p = path.value();
    const usize dot = p.find_last_of('.');
    const usize sep = p.find_last_of("\\/");
    if (dot == std::string::npos || (sep != std::string::npos && dot < sep)) {
        m.set_return(0);
        return;
    }
    std::string ext = p.substr(dot + 1);
    for (char& c : ext) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (shell && ext == "EXE") {
        m.set_return(0);
        return;
    }
    for (const char* t : kTypes)
        if (ext == t) {
            m.set_return(1);
            return;
        }
    m.set_return(0);
}

void not_implemented(Marshaler& m, std::atomic<bool>& once, const char* what) {
    unimplemented_once(once, what);
    set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
    m.set_return(0);
}
void advapi32_SaferSetLevelInformation(Marshaler& m) {
    static std::atomic<bool> once{false};
    not_implemented(m, once, "SaferSetLevelInformation: writing Software Restriction Policy levels");
}
void advapi32_SaferSetPolicyInformation(Marshaler& m) {
    static std::atomic<bool> once{false};
    not_implemented(m, once, "SaferSetPolicyInformation: writing Software Restriction Policy");
}
void advapi32_SaferRecordEventLogEntry(Marshaler& m) {
    static std::atomic<bool> once{false};
    not_implemented(m, once, "SaferRecordEventLogEntry: the Software Restriction Policy event log");
}

}  // namespace

// ---- The token a level computes (SecurityStubs internals) ------------------------

u32 SecurityStubs::compute_safer_token(Handle in, u32 level, bool null_if_equal, bool make_inert, Handle& out) {
    constexpr u32 kEnabled = 0x4, kRestrictingAttrs = 0x7, kLabel = 0x20;
    out = 0;
    if (in != 0 && !is_token_handle(in)) return error_codes::ERROR_INVALID_HANDLE;
    TokenState state;
    if (in != 0) {
        state = token_state(in);
    } else {
        std::shared_ptr<TokenState> thread;
        {
            std::lock_guard lock(m_token_mutex);
            if (auto it = m_thread_token_states.find(thread_token_key(0xFFFFFFFEu)); it != m_thread_token_states.end())
                thread = it->second;
        }
        state = thread ? *thread : token_state(0xFFFFFFFCu);
    }
    if (level == kFullyTrusted && null_if_equal) return 0;

    const std::vector<u8> user = synthetic_sid();
    const std::vector<u8> admins = sid_of(5, {32, 544});
    const std::vector<u8> restricted = sid_of(5, {12});
    const auto add_ace = [&](const std::vector<u8>& sid) {
        // ACCESS_ALLOWED_ACE, OBJECT_INHERIT | CONTAINER_INHERIT, GENERIC_ALL.
        std::vector<u8>& acl = state.default_dacl;
        if (acl.size() < 8) acl = {2, 0, 8, 0, 0, 0, 0, 0};
        const u16 ace_size = static_cast<u16>(8 + sid.size());
        std::vector<u8> ace(8, 0);
        ace[0] = 0;
        ace[1] = 0x3;
        std::memcpy(ace.data() + 2, &ace_size, 2);
        const u32 mask = 0x10000000u;
        std::memcpy(ace.data() + 4, &mask, 4);
        ace.insert(ace.end(), sid.begin(), sid.end());
        acl.insert(acl.end(), ace.begin(), ace.end());
        u16 size = 0, count = 0;
        std::memcpy(&size, acl.data() + 2, 2);
        std::memcpy(&count, acl.data() + 4, 2);
        size = static_cast<u16>(acl.size());
        ++count;
        std::memcpy(acl.data() + 2, &size, 2);
        std::memcpy(acl.data() + 4, &count, 2);
    };
    add_ace(user);
    if (level != kFullyTrusted) {
        const std::vector<TokenGroup> groups = token_groups(state);
        const auto is_label = [](const std::vector<u8>& sid) { return sid.size() >= 8 && sid[7] == 16; };
        const std::vector<u8> everyone = sid_of(1, {0}), users = sid_of(5, {32, 545}), authenticated = sid_of(5, {11}),
                              interactive = sid_of(5, {4});
        if (level == kUntrusted) {
            for (const TokenGroup& g : groups) {
                if (g.sid == everyone || g.sid == users || g.sid == authenticated || is_label(g.sid)) continue;
                state.disabled_sids.push_back({g.sid, 0});
            }
            for (const auto* sid : {&restricted, &everyone, &interactive, &authenticated, &users})
                state.restricting_sids.push_back({*sid, kRestrictingAttrs});
        } else {
            state.disabled_sids.push_back({admins, 0});
            if (level == kConstrained) {
                for (const TokenGroup& g : groups) {
                    if (g.sid == admins) continue;
                    if ((g.attributes & kEnabled) == 0 && (g.attributes & kLabel) == 0) continue;
                    state.restricting_sids.push_back({g.sid, kRestrictingAttrs});
                }
                state.restricting_sids.push_back({restricted, kRestrictingAttrs});
            }
        }
        if (level == kConstrained || level == kUntrusted) add_ace(restricted);
        std::erase_if(state.privileges, [](const TokenPrivilege& p) { return p.luid != 23u; });
        state.has_restrictions = true;
        state.owner = user;
    }
    if (make_inert) state.sandbox_inert = true;
    state.type = 1;  // TokenPrimary
    out = m_handles.allocate(HandleType::Token, nullptr);
    if (out == 0) return error_codes::ERROR_NOT_ENOUGH_MEMORY;
    std::lock_guard lock(m_token_mutex);
    state.token_id = m_next_token_luid++;
    state.modified_id = m_next_token_luid++;
    m_token_states[out] = std::make_shared<TokenState>(std::move(state));
    return 0;
}

void add_safer_exports(DllExports& exports, SecurityStubs& stubs) {
    exports.entries.push_back(ExportEntry{"SaferCreateLevel", 0, advapi32_SaferCreateLevel, 20});
    exports.entries.push_back(ExportEntry{"SaferCloseLevel", 0, advapi32_SaferCloseLevel, 4});
    exports.entries.push_back(ExportEntry{"SaferGetLevelInformation", 0, advapi32_SaferGetLevelInformation, 20});
    exports.entries.push_back(ExportEntry{"SaferGetPolicyInformation", 0, advapi32_SaferGetPolicyInformation, 24});
    exports.entries.push_back(ExportEntry{"SaferIdentifyLevel", 0, advapi32_SaferIdentifyLevel, 16});
    exports.entries.push_back(ExportEntry{"SaferiIsExecutableFileType", 0, advapi32_SaferiIsExecutableFileType, 8});
    exports.entries.push_back(ExportEntry{"SaferSetLevelInformation", 0, advapi32_SaferSetLevelInformation, 16});
    exports.entries.push_back(ExportEntry{"SaferSetPolicyInformation", 0, advapi32_SaferSetPolicyInformation, 20});
    exports.entries.push_back(ExportEntry{"SaferRecordEventLogEntry", 0, advapi32_SaferRecordEventLogEntry, 12});
    exports.entries.push_back(ExportEntry{"SaferComputeTokenFromLevel", 0,
                                  [&stubs](Marshaler& m) { advapi32_SaferComputeTokenFromLevel(m, stubs); }, 20});
}

}  // namespace vitreo::winapi::advapi32
