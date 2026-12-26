// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file crypt_binary_to_string.hpp
/// @brief The text CryptBinaryToStringA / CryptBinaryToStringW produce.
///
/// Learn (wincrypt CryptBinaryToStringW) names the formats and the new-line
/// modifiers. The text of each format, the valid flag bits and the errors are
/// measured: tools/oracle_probe/crypt_binary_to_string_probe.c,
/// crypt_binary_to_string_probe.expected (Windows 11, x64 and x86 identical).

#include <vitreo/types.hpp>

#include <optional>
#include <span>
#include <string>

namespace vitreo::winapi::inline crypt32 {

inline constexpr u32 kCryptStringBinary = 0x2;

/// The text for @p data in the format @p flags names, or nullopt when the
/// flags name no format (the call fails with ERROR_INVALID_PARAMETER). For
/// CRYPT_STRING_BINARY the "text" is the bytes themselves.
[[nodiscard]] std::optional<std::string> format_crypt_binary(
    std::span<const u8> data, u32 flags);

}  // namespace vitreo::winapi::crypt32
