#pragma once

/// @file shlwapi_path_staples.hpp
/// @brief PathCommonPrefix, PathIsFileSpec, PathIsUNCServerShare and
///        PathUnExpandEnvStrings (A and W); shlwapi_path_staples.cpp.

#include "winapi/core/thunk_registry.hpp"

#include <optional>
#include <vector>

namespace vitreo::winapi::inline kernel32 { class EnvironmentManager; }

namespace vitreo::winapi::inline shlwapi {

/// The process environment PathUnExpandEnvStrings reads (set once at process
/// start; without it nothing is ever replaced and the call is FALSE).
void set_shlwapi_environment(const EnvironmentManager* env);

void add_shlwapi_path_staples(DllExports& exports);

// The rules, exposed for the unit tests (UTF-16 units; @p wide selects the
// case mapping).
[[nodiscard]] usize common_prefix_count(const std::vector<u16>& a, const std::vector<u16>& b,
                                        bool wide);
[[nodiscard]] bool is_file_spec(const std::vector<u16>& s);
[[nodiscard]] bool is_unc_server_share(const std::vector<u16>& s);
[[nodiscard]] std::optional<std::vector<u16>> unexpand(const std::vector<u16>& path,
                                                       const EnvironmentManager* env);

} // namespace vitreo::winapi::shlwapi
