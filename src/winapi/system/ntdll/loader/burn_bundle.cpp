// SPDX-License-Identifier: LGPL-2.1-only
/// @file burn_bundle.cpp
/// @brief The cabinets inside a WiX Burn installer (see the header).

#include "winapi/system/ntdll/loader/burn_bundle.hpp"

#include <cstring>
#include <optional>
#include <string_view>

namespace vitreo::winapi::inline ntdll {

namespace {

std::optional<u32> u32_at(std::span<const u8> bytes, u64 offset) {
    if (offset > bytes.size() || bytes.size() - offset < 4) return std::nullopt;
    u32 value = 0;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

/// The raw data of the image's ".wixburn" section (Learn, "PE Format"), or
/// an empty span.
std::span<const u8> burn_section(std::span<const u8> image) {
    constexpr u32 kPeSignature = 0x00004550u;
    constexpr std::string_view kName = ".wixburn";  // all eight bytes of Name
    constexpr u64 kFileHeaderEnd = 24, kSectionHeader = 40;
    if (image.size() < 0x40 || image[0] != 'M' || image[1] != 'Z') return {};
    const u64 pe = *u32_at(image, 0x3C);
    const auto counts = u32_at(image, pe + 4);          // Machine, NumberOfSections
    const auto optional_header = u32_at(image, pe + 20);  // SizeOfOptionalHeader
    if (u32_at(image, pe) != kPeSignature || !counts || !optional_header) return {};
    u64 at = pe + kFileHeaderEnd + (*optional_header & 0xFFFFu);
    for (u32 left = *counts >> 16; left != 0; --left, at += kSectionHeader) {
        const auto size = u32_at(image, at + 16);     // SizeOfRawData
        const auto offset = u32_at(image, at + 20);   // PointerToRawData
        if (!size || !offset) return {};
        if (std::memcmp(image.data() + at, kName.data(), kName.size()) != 0) continue;
        if (*offset > image.size() || *size > image.size() - *offset) return {};
        return image.subspan(*offset, *size);
    }
    return {};
}

}  // namespace

std::vector<std::span<const u8>> burn_containers(std::span<const u8> image) {
    constexpr u32 kMagic = 0x00F14300u, kVersion = 2, kFormatCabinet = 1, kMaxContainers = 64;
    const std::span<const u8> header = burn_section(image);
    const auto engine_size = u32_at(header, 24);
    const auto signature_offset = u32_at(header, 32);
    const auto signature_size = u32_at(header, 36);
    const auto format = u32_at(header, 40);
    const auto count = u32_at(header, 44);
    if (u32_at(header, 0) != kMagic || u32_at(header, 4) != kVersion || !engine_size ||
        !signature_offset || !signature_size || format != kFormatCabinet || !count ||
        *count > kMaxContainers) {
        return {};
    }
    std::vector<std::span<const u8>> containers;
    u64 at = *engine_size;
    for (u32 i = 0; i < *count; ++i) {
        const auto size = u32_at(header, 48 + u64{4} * i);
        if (!size || at > image.size() || *size > image.size() - at) return {};
        containers.push_back(image.subspan(at, *size));
        at += *size;
        // The engine and its user interface were signed as one file before
        // the other containers were added.
        if (i == 0 && *signature_offset != 0) at = u64{*signature_offset} + *signature_size;
    }
    return containers;
}

}  // namespace vitreo::winapi::ntdll
