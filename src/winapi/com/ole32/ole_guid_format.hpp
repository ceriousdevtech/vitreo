// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file ole_guid_format.hpp
/// @brief ole32's "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}" GUID formatter,
/// without the IID constants of ole_guid_internal.hpp.

#include <vitreo/guid.hpp>

#include <string>

namespace vitreo::winapi::inline ole32 {

using Guid = vitreo::Guid;

[[nodiscard]] std::string format_guid(const Guid& g);

} // namespace vitreo::winapi::ole32
