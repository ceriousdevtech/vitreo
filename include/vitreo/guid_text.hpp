// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/guid.hpp>

#include <cstdio>
#include <string>

namespace vitreo {

/// The spellings of the 8-4-4-4-12 hexadecimal form.
enum class GuidTextForm : u8 {
    BracedUpper,  ///< StringFromGUID2, registry CLSID keys.
    BracedLower,  ///< RtlStringFromGUID, MMDevice endpoint identifiers.
    PlainUpper,
    PlainLower,   ///< UuidToString.
};

/// Format a GUID using its fields. The result consists of ASCII characters.
[[nodiscard]] inline std::string format_guid_text(const Guid& guid, GuidTextForm form) {
    const bool upper = form == GuidTextForm::BracedUpper || form == GuidTextForm::PlainUpper;
    const bool braced = form == GuidTextForm::BracedUpper || form == GuidTextForm::BracedLower;
    const auto& tail = guid.data4;
    char text[39];
    const usize offset = braced ? 1u : 0u;
    std::snprintf(text + offset, sizeof(text) - offset,
                  upper ? "%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X"
                        : "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  static_cast<unsigned>(guid.data1), static_cast<unsigned>(guid.data2),
                  static_cast<unsigned>(guid.data3), static_cast<unsigned>(tail[0]),
                  static_cast<unsigned>(tail[1]), static_cast<unsigned>(tail[2]),
                  static_cast<unsigned>(tail[3]), static_cast<unsigned>(tail[4]),
                  static_cast<unsigned>(tail[5]), static_cast<unsigned>(tail[6]),
                  static_cast<unsigned>(tail[7]));
    if (braced) {
        text[0] = '{';
        text[37] = '}';
    }
    return std::string(text, braced ? 38u : 36u);
}

}  // namespace vitreo
