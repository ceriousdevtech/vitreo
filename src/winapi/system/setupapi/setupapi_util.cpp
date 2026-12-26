// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/system/setupapi/setupapi_internal.hpp"

#include "winapi/common/guid_text.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_set>

namespace vitreo::winapi::inline setupapi::setupapi_internal {

void log_unimplemented_once(const char* api, const char* what) {
    static std::mutex mutex;
    static std::unordered_set<std::string> seen;
    std::lock_guard lock(mutex);
    if (seen.insert(std::string(api) + '|' + what).second) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED %s: %s\n", api, what);
    }
}

// ---- strings ----------------------------------------------------------------

/// "{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}" from a GUID in memory order.
[[nodiscard]] std::string guid_string(const Guid& g, bool upper) {
    return format_guid_text(g, upper ? GuidTextForm::BracedUpper : GuidTextForm::BracedLower);
}

[[nodiscard]] std::optional<Guid> parse_guid_string(std::string_view text) {
    return parse_guid_braced(text);
}

/// A device instance ID is <enumerator>\<device-id>\<instance>: exactly three
/// non-empty components (s7_cfgmgr_probe locate_onepart/twopart/fourpart/
/// path/trailing all CR_INVALID_DEVICE_ID), no spaces, commas or controls,
/// shorter than MAX_DEVICE_ID_LEN (200).
[[nodiscard]] bool valid_instance_id(std::string_view id) {
    if (id.empty() || id.size() >= 200) return false;
    usize parts = 1;
    usize run = 0;
    for (const char c : id) {
        if (c == '\\') {
            if (run == 0) return false;
            ++parts;
            run = 0;
            continue;
        }
        if (static_cast<unsigned char>(c) <= 0x20 || c == ',') return false;
        ++run;
    }
    return parts == 3 && run != 0;
}

[[nodiscard]] std::string first_component(std::string_view id) {
    const auto pos = id.find('\\');
    return std::string(pos == std::string_view::npos ? id : id.substr(0, pos));
}

[[nodiscard]] std::vector<u8> utf16_bytes(std::string_view text) {
    std::vector<u16> units = utf8_to_utf16(text);
    units.push_back(0);
    std::vector<u8> bytes(units.size() * 2);
    std::memcpy(bytes.data(), units.data(), bytes.size());
    return bytes;
}

[[nodiscard]] std::vector<u8> utf16_multi_bytes(const std::vector<std::string>& list) {
    std::vector<u8> bytes;
    for (const auto& item : list) {
        const auto one = utf16_bytes(item);
        bytes.insert(bytes.end(), one.begin(), one.end());
    }
    bytes.push_back(0);
    bytes.push_back(0);
    return bytes;
}

[[nodiscard]] std::optional<std::string> read_guest_string(
    Marshaler& m, GuestAddr ptr, bool wide) {
    if (ptr == 0) return std::nullopt;
    auto value = wide ? m.read_wide_string(ptr) : m.read_ansi_string(ptr);
    if (value.is_err()) return std::nullopt;
    return value.value();
}

[[nodiscard]] std::optional<Guid> read_guid(Marshaler& m, GuestAddr ptr) {
    if (ptr == 0) return std::nullopt;
    Guid g{};
    if (m.memory().read_bytes(ptr, g.data(), g.size()).is_err()) return std::nullopt;
    return g;
}

} // namespace vitreo::winapi::setupapi::setupapi_internal
