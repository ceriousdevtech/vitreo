// SPDX-License-Identifier: LGPL-2.1-only

/// @file ole_guid_helpers.cpp
/// @brief Shared GUID compare/parse/format helpers for OLE32 TUs.

#include "ole_guid_internal.hpp"
#include "ole_guid_format.hpp"

#include "winapi/common/guid_text.hpp"

#include <cstring>
#include <string>
#include <string_view>

namespace vitreo::winapi::inline ole32 {

namespace {

[[nodiscard]] std::string_view trim_ascii(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

} // namespace

bool guid_equal(const Guid& a, const Guid& b) {
    return a == b;
}

bool parse_guid_string(std::string_view s, Guid& out) {
    // Both braces or none around 8-4-4-4-12, after trimming white space.
    const auto bytes = parse_guid_braced_or_plain(trim_ascii(s));
    if (!bytes) return false;
    std::memcpy(&out, bytes->data(), sizeof(out));
    return true;
}

std::string format_guid(const Guid& g) {
    return format_guid_text(g, GuidTextForm::BracedUpper);
}

} // namespace vitreo::winapi::ole32
