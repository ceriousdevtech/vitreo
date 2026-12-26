// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file ole_guid_internal.hpp
/// @brief Shared GUID compare/parse/format helpers for OLE32 TUs.

#include "com_core.hpp"
#include "vitreo/com_iids.hpp"
#include "ole_guid_format.hpp"

#include <string>
#include <string_view>

namespace vitreo::winapi::inline ole32 {

inline constexpr Guid IID_IUNKNOWN = kIID_IUnknown;

/// IMalloc -- {00000002-0000-0000-C000-000000000046}
inline constexpr Guid IID_IMALLOC{
    0x00000002u, 0x0000u, 0x0000u, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

inline constexpr u32 MEMCTX_TASK = 1;

[[nodiscard]] bool guid_equal(const Guid& a, const Guid& b);
[[nodiscard]] bool parse_guid_string(std::string_view s, Guid& out);

} // namespace vitreo::winapi::ole32
