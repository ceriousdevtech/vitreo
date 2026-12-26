#pragma once

/// @file nt_object_types.hpp
/// @brief The NT object type of a Vitreo handle, as NtQueryObject
///        (ObjectTypeInformation) and the system handle lists report it.

#include <vitreo/common.hpp>
#include "winapi/system/ntdll/object/handle.hpp"

#include <array>
#include <string_view>

namespace vitreo::winapi::inline ntdll {

/// The object type name of a handle of @p type ("Event", "Section", ...),
/// or empty for a handle type with no NT object type.
[[nodiscard]] std::u16string_view nt_object_type_name(HandleType type) noexcept;

/// The 40 bytes of OBJECT_TYPE_INFORMATION from InvalidAttributes through
/// DefaultNonPagedPoolCharge Windows 11 reports for @p type_name
/// (object_type_information_probe), or nullptr for an unrecorded type.
/// Byte 4..19 is the GENERIC_MAPPING, 20..23 ValidAccessMask, 26 TypeIndex.
[[nodiscard]] const std::array<u8, 40>* nt_object_type_constants(std::u16string_view type_name) noexcept;

} // namespace vitreo::winapi::ntdll
