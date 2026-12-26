#pragma once

/// @file guid.hpp
/// @brief The one GUID value type.
///
/// Layout from the GUID structure (Learn ns-guiddef-guid): Data1 unsigned
/// long, Data2 and Data3 unsigned short, Data4 eight bytes. In guest memory
/// Data1..Data3 are little-endian and Data4 is in order, which is also this
/// struct's host layout on little-endian ARM64, so a Guid can be copied
/// to and from guest memory as its 16 bytes.

#include "vitreo/types.hpp"

#include <array>
#include <compare>
#include <cstddef>
#include <functional>

namespace vitreo {

struct Guid {
    u32 data1{0};
    u16 data2{0};
    u16 data3{0};
    std::array<u8, 8> data4{};

    [[nodiscard]] friend constexpr bool operator==(const Guid&, const Guid&) noexcept = default;
    [[nodiscard]] friend constexpr auto operator<=>(const Guid&, const Guid&) noexcept = default;
};

static_assert(sizeof(Guid) == 16, "GUID is 16 bytes (guiddef.h)");
static_assert(offsetof(Guid, data2) == 4 && offsetof(Guid, data3) == 6 && offsetof(Guid, data4) == 8);

/// The Guid whose guest-memory bytes are @p b.
[[nodiscard]] constexpr Guid guid_from_le_bytes(const std::array<u8, 16>& b) noexcept {
    Guid g;
    g.data1 = static_cast<u32>(b[0]) | (static_cast<u32>(b[1]) << 8) | (static_cast<u32>(b[2]) << 16) |
              (static_cast<u32>(b[3]) << 24);
    g.data2 = static_cast<u16>(b[4] | (b[5] << 8));
    g.data3 = static_cast<u16>(b[6] | (b[7] << 8));
    for (usize i = 0; i < 8; ++i) g.data4[i] = b[8 + i];
    return g;
}

/// @p g as it is laid out in guest memory.
[[nodiscard]] constexpr std::array<u8, 16> guid_to_le_bytes(const Guid& g) noexcept {
    std::array<u8, 16> b{};
    for (usize i = 0; i < 4; ++i) b[i] = static_cast<u8>(g.data1 >> (8 * i));
    b[4] = static_cast<u8>(g.data2);
    b[5] = static_cast<u8>(g.data2 >> 8);
    b[6] = static_cast<u8>(g.data3);
    b[7] = static_cast<u8>(g.data3 >> 8);
    for (usize i = 0; i < 8; ++i) b[8 + i] = g.data4[i];
    return b;
}

} // namespace vitreo

template <>
struct std::hash<vitreo::Guid> {
    [[nodiscard]] std::size_t operator()(const vitreo::Guid& g) const noexcept {
        vitreo::u64 lo = g.data1 | (static_cast<vitreo::u64>(g.data2) << 32) | (static_cast<vitreo::u64>(g.data3) << 48);
        vitreo::u64 hi = 0;
        for (vitreo::usize i = 0; i < 8; ++i) hi |= static_cast<vitreo::u64>(g.data4[i]) << (8 * i);
        return std::hash<vitreo::u64>{}(lo ^ (hi * 0x9E3779B97F4A7C15ull));
    }
};
