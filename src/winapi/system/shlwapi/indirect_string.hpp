// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file indirect_string.hpp
/// @brief "@file,-id" indirect strings, shared by advapi32 RegLoadMUIStringW
/// and shlwapi SHLoadIndirectString.
///
/// Learn (RegLoadMUIStringW, SHLoadIndirectString): the string is
/// "@[path\]dllname,-strID[;comment]"; strID names a string-table resource of
/// the module. Measured on Windows 11 (tools/oracle_probe/gimp_misc_probe.c,
/// tests/oracle_data/gimp_misc_probe{32,64}.expected): environment variables
/// in the path are expanded; a missing comma or a non-negative id is
/// ERROR_INVALID_DATA; a module that cannot be found and an id the module
/// does not have are both ERROR_FILE_NOT_FOUND.
///
/// The module is read from the capsule's file system as a PE image (the
/// string table is parsed from its resource directory, as
/// LoadLibraryEx(LOAD_LIBRARY_AS_DATAFILE) + LoadString would). Vitreo's own
/// system DLLs have no image files, so their strings are not available.

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::shlwapi_indirect {

struct IndirectStringHost {
    /// Value of an environment variable (UTF-8), nullopt when unset.
    std::function<std::optional<std::string>(std::string_view name)> env;
    /// The bytes of a file at a full Win32 path (UTF-8), nullopt when it
    /// cannot be opened.
    std::function<std::optional<std::vector<u8>>(std::string_view path)> read_file;
};
void set_indirect_string_host(IndirectStringHost host);

struct IndirectString {
    u32 error{0};  ///< Win32 error; 0 on success
    std::u16string text;
};

/// Resolve @p spec (the text after '@'). A relative module path is tried in
/// each of @p directories in order; with none it is not found.
[[nodiscard]] IndirectString load_indirect_string(std::u16string_view spec,
                                                  std::span<const std::u16string> directories);

/// shlwapi's SHLoadIndirectString export.
void add_shlwapi_indirect_string_exports(DllExports& exports);

/// %VAR% expansion (ExpandEnvironmentStrings rules: an unset variable is
/// left as written).
[[nodiscard]] std::u16string expand_environment(std::u16string_view text);

} // namespace vitreo::winapi::shlwapi_indirect
