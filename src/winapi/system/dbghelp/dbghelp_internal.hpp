// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file dbghelp_internal.hpp
/// @brief The symbol-session state dbghelp.cpp owns, for the exports in
/// dbghelp_ext.cpp.

#include "winapi/system/dbghelp/dbghelp.hpp"
#include "winapi/core/thunk_registry.hpp"

#include <vitreo/common.hpp>

#include <functional>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline dbghelp::detail {

[[nodiscard]] u64 key_for(u64 handle, bool is64);
[[nodiscard]] bool session_exists(u64 key);
/// nullopt (and ERROR_INVALID_HANDLE) without a session; 0 when no module of
/// the session covers @p address.
[[nodiscard]] std::optional<u64> module_base_in_session(u64 key, u64 address);
void no_symbols(const char* api);
/// The process's modules in load order: (base, full path).
[[nodiscard]] std::vector<std::pair<u64, std::string>> process_modules();
/// The modules the session holds (all after an invading SymInitialize or
/// SymRefreshModuleList, else the ones loaded explicitly).
[[nodiscard]] std::vector<std::pair<u64, std::string>> session_modules(u64 key);
/// Add / remove @p base; false when it was already there / not there.
bool session_load(u64 key, u64 base);
bool session_unload(u64 key, u64 base);
void session_invade(u64 key);
[[nodiscard]] u64 module_base_of(u64 address);
[[nodiscard]] u64 runtime_function_of(u64 pc);
[[nodiscard]] std::function<u64(u64, const u64*, usize, bool)> guest_call();
[[nodiscard]] std::string undecorate(const std::string& name, u32 flags);
/// A kernel32 export through the guest-call bridge; nullopt when the runtime
/// wired no export lookup (unit tests).
[[nodiscard]] std::optional<u64> kernel32_call(Marshaler& m, const char* name,
                                               std::initializer_list<u64> args);
/// The symbol enumerations (dbgeng_dbghelp_probe): @p layout names each
/// argument ('p' pointer/DWORD, 'q' DWORD64, 'c' the callback). A NULL
/// callback is TRUE with the last error untouched when @p null_ok, else
/// ERROR_INVALID_PARAMETER; otherwise no session is ERROR_INVALID_HANDLE and
/// a session (Vitreo has no symbols) @p session_error, both FALSE.
void enumerate_rule(Marshaler& m, const char* layout, u32 session_error, bool null_ok,
                    const char* api);
/// SymMatchString's wildcard grammar (dbghelp_ext.cpp glob).
[[nodiscard]] bool match_string(std::u16string_view text, std::u16string_view expression,
                                bool case_sensitive);
/// SymSetParentWindow's window, which SymGetParentWindow reads (process-wide).
[[nodiscard]] u64& parent_window();

} // namespace vitreo::winapi::dbghelp::detail

namespace vitreo::winapi::inline dbghelp {
/// The exports implemented in dbghelp_ext.cpp.
void add_dbghelp_ext_exports(DllExports& exports);
/// The exports the Windows SDK's DbgEng.dll imports beyond those
/// (dbghelp_dbgeng.cpp), the private ordinals included.
void add_dbghelp_dbgeng_exports(DllExports& exports);
/// kernel32 exports the file helpers call (CreateDirectoryA, FindFirstFileW,
/// ...), resolved by the runtime.
void set_dbghelp_export_lookup(std::function<GuestAddr(const char* dll, const char* name)> lookup);
} // namespace vitreo::winapi::dbghelp
