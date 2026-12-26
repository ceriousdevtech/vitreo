// SPDX-License-Identifier: LGPL-2.1-only

/// @file object_attributes.cpp
/// @brief Guest OBJECT_ATTRIBUTES / UNICODE_STRING reader.

#include "winapi/system/ntdll/object/object_attributes.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/nt_status.hpp"

namespace vitreo::winapi::inline ntdll {

u32 object_attributes_size(bool is64) noexcept {
    return is64 ? 48u : 24u;
}

u32 read_object_attributes(const Marshaler& m, GuestAddr oa,
                           const ObjectAttributesPolicy& policy, ObjectAttributes& out) {
    const bool is64 = m.cpu_is_64bit();
    const u32 ptr = is64 ? 8u : 4u;
    if (policy.check_alignment && is64 && (oa & (ptr - 1u)) != 0) {
        return nt_status::STATUS_DATATYPE_MISALIGNMENT;
    }
    const auto length = m.read_u32(oa);
    if (length.is_err()) return policy.fault_status;
    if (length.value() != object_attributes_size(is64)) return nt_status::STATUS_INVALID_PARAMETER;
    const auto root = m.read_ptr(oa + ptr);
    const auto name = m.read_ptr(oa + 2u * ptr);
    const auto attributes = m.read_u32(oa + 3u * ptr);
    if (root.is_err() || name.is_err() || attributes.is_err()) return policy.fault_status;
    if ((attributes.value() & ~policy.valid_attributes) != 0) {
        return nt_status::STATUS_INVALID_PARAMETER;
    }
    GuestAddr security_descriptor = 0;
    GuestAddr security_qos = 0;
    if (policy.read_security) {
        const auto descriptor = m.read_ptr(oa + 4u * ptr);
        const auto qos = m.read_ptr(oa + 5u * ptr);
        if (descriptor.is_err() || qos.is_err()) return policy.fault_status;
        security_descriptor = descriptor.value();
        security_qos = qos.value();
    }
    out = {root.value(), static_cast<GuestAddr>(name.value()),
           attributes.value(), security_descriptor, security_qos};
    return nt_status::STATUS_SUCCESS;
}

u32 read_object_name_header(const Marshaler& m, GuestAddr unicode_string,
                            u32 fault_status, ObjectNameHeader& out) {
    const auto bytes = m.read_u16(unicode_string);
    const auto buffer = m.read_ptr(unicode_string + (m.cpu_is_64bit() ? 8u : 4u));
    if (bytes.is_err() || buffer.is_err()) return fault_status;
    out = {bytes.value(), buffer.value()};
    return nt_status::STATUS_SUCCESS;
}

u32 read_object_name(const Marshaler& m, GuestAddr unicode_string, u32 fault_status,
                     bool buffer_first, std::u16string& name) {
    ObjectNameHeader header;
    const u32 status = read_object_name_header(m, unicode_string, fault_status, header);
    if (status != nt_status::STATUS_SUCCESS) return status;
    return read_object_name(m, header, fault_status, buffer_first, name);
}

u32 read_object_name(const Marshaler& m, const ObjectNameHeader& header,
                     u32 fault_status, bool buffer_first, std::u16string& name) {
    const u32 length = header.bytes;
    const GuestAddr base = header.buffer;
    const bool odd = (length & 1u) != 0;
    if (odd && !buffer_first) return nt_status::STATUS_OBJECT_NAME_INVALID;
    name.assign(length / 2u, u'\0');
    for (u32 i = 0; i < length / 2u; ++i) {
        const auto unit = m.read_u16(base + i * 2u);
        if (unit.is_err()) return fault_status;
        name[i] = static_cast<char16_t>(unit.value());
    }
    if (odd) {
        if (m.read_u8(base + length - 1u).is_err()) return fault_status;
        return nt_status::STATUS_OBJECT_NAME_INVALID;
    }
    return nt_status::STATUS_SUCCESS;
}

}  // namespace vitreo::winapi::inline ntdll
