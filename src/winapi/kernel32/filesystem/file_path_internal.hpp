// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file file_path_internal.hpp
/// @brief Shared Windows path classifiers for FileManager TUs.

#include <vitreo/common.hpp>

#include <optional>
#include <string>
#include <string_view>
#include "vitreo/case_fold.hpp"
#include "winapi/system/ntdll/object/handle.hpp"

namespace vitreo::winapi::inline kernel32 {

[[nodiscard]] std::optional<std::string> dos_device_name(std::string_view path);
/// N for a lower-cased DOS device name "physicaldriveN" (decimal, no sign),
/// otherwise nullopt.
[[nodiscard]] std::optional<u32> physical_drive_number(std::string_view device);

/// @p handle as a call that answers INVALID_HANDLE_VALUE on failure returns
/// it. That is (HANDLE)(LONG_PTR)-1: a 64-bit caller compares all 64 bits, so
/// a zero-extended INVALID_HANDLE would look like a handle.
[[nodiscard]] constexpr u64 guest_file_handle(bool is_64bit, Handle handle) noexcept {
    return handle == INVALID_HANDLE && is_64bit ? ~u64{0} : static_cast<u64>(handle);
}

} // namespace vitreo::winapi::kernel32
