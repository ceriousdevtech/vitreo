#pragma once

/// @file guest_text.hpp
/// @brief UTF-16 strings read out of guest memory.
///
/// Windows has no generic string limit and no generic bad-pointer result: path
/// APIs stop at 32,767 characters (Learn "Naming Files, Paths, and
/// Namespaces"), window class names at 256, registry value names at 16,383,
/// and an unreadable string is an access violation, ERROR_NOACCESS or
/// E_POINTER depending on the API. So every call names its cap and both
/// failure policies; nothing here has a default.

#include <vitreo/common.hpp>
#include "core/memory/guest_memory.hpp"

#include <limits>
#include <optional>
#include <string>

namespace vitreo::winapi::guest_text {

/// What an unreadable unit does: fail the whole read, or end the string there.
enum class OnFault : u8 { Fail, Truncate };
/// What a string longer than the cap does: fail, or keep the first max units.
enum class OnCap : u8 { Fail, Truncate };

/// A cap no string reaches.
inline constexpr usize kNoCap = std::numeric_limits<usize>::max();

struct U16zLimits {
    usize max_units;
    OnFault on_fault;
    OnCap on_cap;
};

/// The NUL-terminated UTF-16 string at @p at, without its NUL.
///
/// nullopt for a NULL @p at, for an unreadable unit under OnFault::Fail, and
/// for a string longer than @p max_units under OnCap::Fail (the unit at index
/// @p max_units is read to tell). Under OnCap::Truncate no unit past
/// @p max_units is read.
[[nodiscard]] inline std::optional<std::u16string> read_u16z(const GuestMemory& memory, GuestAddr at,
                                                             usize max_units, OnFault on_fault, OnCap on_cap) {
    if (at == 0) return std::nullopt;
    std::u16string out;
    for (usize i = 0;; ++i) {
        if (i == max_units && on_cap == OnCap::Truncate) return out;
        const auto unit = memory.read_u16(at + i * 2);
        if (unit.is_err()) {
            if (on_fault == OnFault::Fail) return std::nullopt;
            return out;
        }
        if (unit.value() == 0) return out;
        if (i == max_units) return std::nullopt;
        out.push_back(static_cast<char16_t>(unit.value()));
    }
}

[[nodiscard]] inline std::optional<std::u16string> read_u16z(const GuestMemory& memory, GuestAddr at,
                                                             const U16zLimits& limits) {
    return read_u16z(memory, at, limits.max_units, limits.on_fault, limits.on_cap);
}

/// Exactly @p count UTF-16 units at @p at, NULs included.
///
/// nullopt for a NULL @p at and for an unreadable unit under OnFault::Fail;
/// under OnFault::Truncate the units before the first unreadable one.
[[nodiscard]] inline std::optional<std::u16string> read_u16n(const GuestMemory& memory, GuestAddr at,
                                                             usize count, OnFault on_fault) {
    if (at == 0) return std::nullopt;
    std::u16string out;
    for (usize i = 0; i < count; ++i) {
        const auto unit = memory.read_u16(at + i * 2);
        if (unit.is_err()) {
            if (on_fault == OnFault::Fail) return std::nullopt;
            return out;
        }
        out.push_back(static_cast<char16_t>(unit.value()));
    }
    return out;
}

} // namespace vitreo::winapi::guest_text
