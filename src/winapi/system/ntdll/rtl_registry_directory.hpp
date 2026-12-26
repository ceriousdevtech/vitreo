// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file rtl_registry_directory.hpp
/// @brief RtlQueryRegistryValues(Ex), RtlCheckRegistryKey,
///        RtlSetCurrentDirectory_U, RtlGet/SetCurrentTransaction
///        (rtl_registry_directory.cpp) and the services they use.

#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

#include <functional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline ntdll {

/// The registry and current-directory operations, as advapi32 / kernel32
/// implement them. Each returns a Win32 error (0 = success).
struct RtlRegistryServices {
    std::function<u32(u64 root, const std::wstring& subkey, u64& key)> open_key;
    std::function<u32(u64 key)> close_key;
    /// The value's type and data; @p expand expands REG_EXPAND_SZ.
    std::function<u32(u64 key, const std::wstring& name, u32& type, std::vector<u8>& data,
                      u32& size, bool expand)> query_value;
    std::function<u32(u64 key, const std::wstring& name)> delete_value;
    std::function<u32(const std::string& path)> change_directory;
};

void append_rtl_registry_directory_exports(NtdllExtManager& mgr, DllExports& exports,
                                           RtlRegistryServices services);

}  // namespace vitreo::winapi::ntdll
