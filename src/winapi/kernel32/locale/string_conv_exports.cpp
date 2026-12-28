// SPDX-License-Identifier: LGPL-2.1-only

/// @file string_conv_exports.cpp
/// @brief kernel32 MultiByteToWideChar / WideCharToMultiByte exports (WIN32-034)

#include "winapi/kernel32/locale/string_conv_exports.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Win32 API Thunk Implementations
// =============================================================================

namespace {

/// Read a guest string: exactly @p len units, or up to and including the
/// terminator when @p len is -1. False if the memory is unreadable.
template <typename T>
bool read_guest_units(GuestMemory& mem, GuestAddr at, i32 len,
                      std::vector<T>& out) {
    out.clear();
    if (len >= 0) {
        out.resize(static_cast<usize>(len));
        return len == 0 ||
               mem.read_bytes(at, reinterpret_cast<u8*>(out.data()),
                              out.size() * sizeof(T)).is_ok();
    }
    for (GuestAddr p = at;; p += sizeof(T)) {
        T unit{};
        if (mem.read_bytes(p, reinterpret_cast<u8*>(&unit), sizeof(T)).is_err()) {
            return false;
        }
        out.push_back(unit);
        if (unit == 0) return true;
    }
}

/// Room for a conversion of @p source_units into a buffer the caller says
/// holds @p claimed units. Callers pass INT_MAX for "large enough" (the real
/// size is then theirs to know), so the claim is no size to allocate. No unit
/// of any code page becomes more than eight: UTF-7 needs five bytes, UTF-8
/// three, and MB_COMPOSITE splits a character into at most three.
usize conversion_room(i32 claimed, usize source_units) {
    return std::min(static_cast<usize>(claimed), source_units * 8 + 16);
}

constexpr u32 kErrorInvalidParameter = 87;
constexpr u32 kErrorNoAccess = 998;

} // namespace

// Learn MultiByteToWideChar, with every behaviour Learn leaves open measured
// on Windows (src/winapi/kernel32/locale/codepage_convert.hpp lists the
// probes). The conversion itself lives in codepage_convert.cpp.
void impl_MultiByteToWideChar(Marshaler& m) {
    const u32 code_page = static_cast<u32>(m.arg(0));
    const u32 flags = static_cast<u32>(m.arg(1));
    const GuestAddr src_ptr = m.arg_ptr(2);
    const i32 src_len = static_cast<i32>(m.arg(3));
    const GuestAddr dst_ptr = m.arg_ptr(4);
    const i32 dst_len = static_cast<i32>(m.arg(5));
    auto fail = [&](u32 error) {
        set_last_error(error);
        m.set_return(0);
    };
    // Learn / Windows mbwc_arg_probe: cbMultiByte 0, NULL source, and
    // overlapping buffers fail ERROR_INVALID_PARAMETER. Any negative length
    // (not only -1) means null-terminated; Vitreo must not reject -2/-5.
    const i32 effective_src_len = src_len < 0 ? -1 : src_len;
    if (src_ptr == 0 || effective_src_len == 0 || dst_len < 0 ||
        (dst_len > 0 && dst_ptr == 0) || (dst_len > 0 && dst_ptr == src_ptr)) {
        fail(kErrorInvalidParameter);
        return;
    }
    std::vector<u8> src;
    if (!read_guest_units(m.memory(), src_ptr, effective_src_len, src)) {
        fail(kErrorNoAccess);
        return;
    }
    std::vector<u16> dst(conversion_room(dst_len, src.size()));
    const auto r = codepage::multi_byte_to_wide(code_page, flags, src.data(),
                                                src.size(), dst.data(),
                                                dst.size());
    const u32 stored = r.ok() ? (dst_len > 0 ? r.count : 0) : r.written;
    if (stored != 0) {
        (void)m.memory().write_bytes(dst_ptr, reinterpret_cast<const u8*>(dst.data()),
                                     stored * sizeof(u16));
    }
    if (!r.ok()) {
        fail(r.error);
        return;
    }
    m.set_return(r.count);
}

// Learn WideCharToMultiByte, measured the same way.
void impl_WideCharToMultiByte(Marshaler& m) {
    const u32 code_page = static_cast<u32>(m.arg(0));
    const u32 flags = static_cast<u32>(m.arg(1));
    const GuestAddr src_ptr = m.arg_ptr(2);
    const i32 src_len = static_cast<i32>(m.arg(3));
    const GuestAddr dst_ptr = m.arg_ptr(4);
    const i32 dst_len = static_cast<i32>(m.arg(5));
    const GuestAddr default_ptr = m.arg_ptr(6);
    const GuestAddr used_ptr = m.arg_ptr(7);
    auto fail = [&](u32 error) {
        set_last_error(error);
        m.set_return(0);
    };
    // Same rules as MultiByteToWideChar (mbwc_arg_probe): any negative
    // cchWideChar is null-terminated; NULL lpMultiByteStr with nonzero
    // cbMultiByte is not a size query.
    const i32 effective_src_len = src_len < 0 ? -1 : src_len;
    if (src_ptr == 0 || effective_src_len == 0 || dst_len < 0 ||
        (dst_len > 0 && dst_ptr == 0) || (dst_len > 0 && dst_ptr == src_ptr)) {
        fail(kErrorInvalidParameter);
        return;
    }
    std::vector<u16> src;
    if (!read_guest_units(m.memory(), src_ptr, effective_src_len, src)) {
        fail(kErrorNoAccess);
        return;
    }
    u8 default_char = 0;
    if (default_ptr != 0) {
        auto d = m.memory().read_u8(default_ptr);
        if (d.is_err()) {
            fail(kErrorNoAccess);
            return;
        }
        default_char = d.value();
    }
    std::vector<u8> dst(conversion_room(dst_len, src.size()));
    const auto r = codepage::wide_to_multi_byte(
        code_page, flags, src.data(), src.size(), dst.data(), dst.size(),
        default_ptr != 0 ? &default_char : nullptr, used_ptr != 0);
    const u32 stored = r.ok() ? (dst_len > 0 ? r.count : 0) : r.written;
    if (stored != 0) (void)m.memory().write_bytes(dst_ptr, dst.data(), stored);
    // Measured: lpUsedDefaultChar is written on success and when the buffer
    // was too small, not when the arguments were rejected.
    if (used_ptr != 0 && (r.ok() || r.error == 122)) {
        (void)m.memory().write_u32(used_ptr, r.used_default ? 1u : 0u);
    }
    if (!r.ok()) {
        fail(r.error);
        return;
    }
    m.set_return(r.count);
}

// =============================================================================
// DLL Export Table
// =============================================================================

DllExports make_string_conv_exports() {
    DllExports exports;
    exports.entries.reserve(2);

    // MultiByteToWideChar (6 args, stdcall_bytes=24)
    exports.entries.push_back(ExportEntry{
        "MultiByteToWideChar",
        1,
        impl_MultiByteToWideChar,
        24
    });

    // WideCharToMultiByte (8 args, stdcall_bytes=32)
    exports.entries.push_back(ExportEntry{
        "WideCharToMultiByte",
        2,
        impl_WideCharToMultiByte,
        32
    });

    return exports;
}

} // namespace vitreo::winapi::kernel32
