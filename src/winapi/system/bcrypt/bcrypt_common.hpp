// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file bcrypt_common.hpp
/// @brief Guest-memory and UTF-16 helpers shared by the bcrypt asymmetric
/// providers (bcrypt_ecc.cpp, bcrypt_dh.cpp) and their KDFs (bcrypt_kdf.cpp).

#include <vitreo/case_fold.hpp>
#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/core/guest_text.hpp"

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::bcrypt_common {

inline bool equals(std::u16string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i)
        if (a[i] != static_cast<unsigned char>(b[i])) return false;
    return true;
}

inline std::u16string widen(std::string_view s) { return std::u16string(s.begin(), s.end()); }

/// One `[vitreo] UNIMPLEMENTED bcrypt.dll!<api>: <case>` line per case.
inline void report_unimplemented(const char* api, const std::string& what) {
    static std::mutex mutex;
    static std::set<std::string> seen;
    std::lock_guard<std::mutex> lock(mutex);
    if (seen.insert(std::string(api) + ":" + what).second)
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED bcrypt.dll!%s: %s\n", api, what.c_str());
}

/// NUL-terminated UTF-16 guest string (at most 4096 units); `ok` false when
/// `addr` is NULL, unreadable or unterminated.
inline std::u16string read_name(Marshaler& m, GuestAddr addr, bool& ok) {
    auto name =
        guest_text::read_u16z(m.memory(), addr, 4095, guest_text::OnFault::Fail, guest_text::OnCap::Fail);
    ok = name.has_value();
    return name.value_or(u"");
}

/// A UTF-16 string that must be NUL-terminated within `data` (the
/// cbInput/cbBuffer rule Windows applies to ECCCurveName, KDF_HASH_ALGORITHM
/// and HkdfHashAlgorithm: unterminated, empty or odd buffers are refused).
inline std::optional<std::u16string> bounded_name(const std::vector<u8>& data) {
    std::u16string out;
    for (usize i = 0; i + 1 < data.size(); i += 2) {
        const char16_t c = static_cast<char16_t>(data[i] | (data[i + 1] << 8));
        if (c == 0) return out;
        out.push_back(c);
    }
    return std::nullopt;
}

inline bool read_guest(Marshaler& m, GuestAddr addr, usize size, std::vector<u8>& out) {
    out.resize(size);
    return size == 0 || m.memory().read_bytes(addr, out.data(), size).is_ok();
}

inline bool write_guest(Marshaler& m, GuestAddr addr, const std::vector<u8>& data) {
    return data.empty() || m.memory().write_bytes(addr, data.data(), data.size()).is_ok();
}

inline std::vector<u8> u16_bytes(std::u16string_view s) {
    std::vector<u8> out;
    out.reserve((s.size() + 1) * 2);
    for (char16_t c : s) {
        out.push_back(static_cast<u8>(c));
        out.push_back(static_cast<u8>(c >> 8));
    }
    out.push_back(0);
    out.push_back(0);
    return out;
}

inline std::vector<u8> le32(u32 v) { return {u8(v), u8(v >> 8), u8(v >> 16), u8(v >> 24)}; }

inline u32 rd32(const u8* p) { return u32(p[0]) | (u32(p[1]) << 8) | (u32(p[2]) << 16) | (u32(p[3]) << 24); }

inline void append(std::vector<u8>& out, const u8* p, usize n) { out.insert(out.end(), p, p + n); }
inline void append(std::vector<u8>& out, const std::vector<u8>& v) { out.insert(out.end(), v.begin(), v.end()); }

inline bool all_zero(const std::vector<u8>& v) {
    return std::all_of(v.begin(), v.end(), [](u8 c) { return c == 0; });
}

/// A property value: written to *pcbResult, then to pbOutput when it fits
/// (NULL pbOutput is the size query). Returns the NTSTATUS.
inline u32 put_property(Marshaler& m, const std::vector<u8>& value, GuestAddr pb_output, u32 cb_output,
                        GuestAddr pcb_result, u32 invalid_parameter, u32 buffer_too_small) {
    if (m.memory().write_u32(pcb_result, static_cast<u32>(value.size())).is_err()) return invalid_parameter;
    if (pb_output == 0) return 0;
    if (cb_output < value.size()) return buffer_too_small;
    return write_guest(m, pb_output, value) ? 0 : invalid_parameter;
}

} // namespace vitreo::winapi::bcrypt_common
