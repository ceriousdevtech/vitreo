// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file object_attributes.hpp
/// @brief The one guest OBJECT_ATTRIBUTES / UNICODE_STRING reader.
///
/// Layout (Learn, ntdef.h _OBJECT_ATTRIBUTES): Length, RootDirectory,
/// ObjectName, Attributes, SecurityDescriptor, SecurityQualityOfService at
/// pointer-sized strides; InitializeObjectAttributes sets Length = sizeof.
/// UNICODE_STRING is Length and MaximumLength (USHORT) then a pointer-sized
/// Buffer. The statuses are undocumented; each service passes the policy its
/// oracle probe measured, and keeps the NULL-attributes, NULL-name and
/// RootDirectory rules, which differ by object type.

#include <vitreo/common.hpp>

#include <string>

#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline ntdll {

struct ObjectAttributes {
    u64 root = 0;
    GuestAddr object_name = 0;  ///< PUNICODE_STRING; 0 when there is none
    u32 attributes = 0;
    GuestAddr security_descriptor = 0;
    GuestAddr security_qos = 0;
};

struct ObjectAttributesPolicy {
    /// The status for an unreadable structure or name buffer.
    u32 fault_status = 0xC0000005u;  // STATUS_ACCESS_VIOLATION
    /// Attributes bits the service accepts; any other is
    /// STATUS_INVALID_PARAMETER.
    u32 valid_attributes = 0xFFFFFFFFu;
    /// A native x64 caller's structure must be pointer-aligned
    /// (STATUS_DATATYPE_MISALIGNMENT); WoW64 copies it first.
    bool check_alignment = false;
    /// Read the trailing SecurityDescriptor and SecurityQualityOfService pointers.
    bool read_security = false;
};

/// OBJECT_ATTRIBUTES.Length the caller's bitness requires: 48 or 24.
[[nodiscard]] u32 object_attributes_size(bool is64) noexcept;

/// Reads the structure at @p oa (non-zero): the alignment, Length (not the
/// size: STATUS_INVALID_PARAMETER), the fields, then the Attributes bits.
/// Returns 0 or the failing status.
[[nodiscard]] u32 read_object_attributes(const Marshaler& m, GuestAddr oa,
                                         const ObjectAttributesPolicy& policy,
                                         ObjectAttributes& out);

struct ObjectNameHeader {
    u16 bytes = 0;
    GuestAddr buffer = 0;
};

/// Read Length and Buffer without touching the name data.
[[nodiscard]] u32 read_object_name_header(const Marshaler& m, GuestAddr unicode_string,
                                         u32 fault_status, ObjectNameHeader& out);

/// Read the text of a previously captured UNICODE_STRING.
[[nodiscard]] u32 read_object_name(const Marshaler& m, const ObjectNameHeader& header,
                                  u32 fault_status, bool buffer_first, std::u16string& name);

/// Reads the UNICODE_STRING at @p unicode_string (non-zero). An odd Length is
/// STATUS_OBJECT_NAME_INVALID; a zero Length is an empty name and Buffer is
/// not read. With @p buffer_first the whole buffer is read before the Length
/// is checked (the WoW64 file thunks capture it), so an odd Length over an
/// unreadable buffer faults instead.
[[nodiscard]] u32 read_object_name(const Marshaler& m, GuestAddr unicode_string,
                                   u32 fault_status, bool buffer_first,
                                   std::u16string& name);

}  // namespace vitreo::winapi::inline ntdll
