// SPDX-License-Identifier: LGPL-2.1-only
/// @file hash.hpp
/// @brief FNV-1a, 32- and 64-bit, over bytes. Header-only, no link deps.
///
/// One definition of the byte loop `h = (h ^ byte) * prime` for the whole
/// tree. Several callers feed an on-disk format or a cross-process name, so
/// these functions must never change what they compute.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace vitreo {

/// FNV-1a 64-bit offset basis (0xcbf29ce484222325) and prime (0x100000001b3).
inline constexpr std::uint64_t kFnv1a64OffsetBasis = 14695981039346656037ull;
inline constexpr std::uint64_t kFnv1a64Prime = 1099511628211ull;

/// The 64-bit offset basis with its last digit missing. It is not the FNV
/// basis; a number of existing hashes were written with it and some name
/// host resources shared across processes or kept on disk (IPC names, the
/// app-bundle identity, the checkpoint checksum, the D3D12 driver tag), so
/// those callers pass it explicitly and keep their values.
inline constexpr std::uint64_t kFnv1a64TruncatedBasis = 1469598103934665603ull;

/// FNV-1a 32-bit offset basis (0x811c9dc5) and prime (0x01000193).
inline constexpr std::uint32_t kFnv1a32OffsetBasis = 2166136261u;
inline constexpr std::uint32_t kFnv1a32Prime = 16777619u;

/// FNV-1a 64-bit over @p size bytes, continuing from @p hash.
[[nodiscard]] constexpr std::uint64_t fnv1a64_bytes(
    const unsigned char* data, std::size_t size,
    std::uint64_t hash = kFnv1a64OffsetBasis) noexcept {
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= kFnv1a64Prime;
    }
    return hash;
}

/// FNV-1a 64-bit over the object representation at @p data.
[[nodiscard]] inline std::uint64_t fnv1a64_bytes(
    const void* data, std::size_t size,
    std::uint64_t hash = kFnv1a64OffsetBasis) noexcept {
    return fnv1a64_bytes(static_cast<const unsigned char*>(data), size, hash);
}

/// FNV-1a 64-bit over the characters of @p text, each taken as an unsigned
/// byte. No terminator is hashed.
[[nodiscard]] constexpr std::uint64_t fnv1a64(
    std::string_view text, std::uint64_t hash = kFnv1a64OffsetBasis) noexcept {
    for (const char c : text) {
        hash ^= static_cast<unsigned char>(c);
        hash *= kFnv1a64Prime;
    }
    return hash;
}

/// FNV-1a 32-bit over @p size bytes, continuing from @p hash.
[[nodiscard]] constexpr std::uint32_t fnv1a32_bytes(
    const unsigned char* data, std::size_t size,
    std::uint32_t hash = kFnv1a32OffsetBasis) noexcept {
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= kFnv1a32Prime;
    }
    return hash;
}

/// FNV-1a 32-bit over the object representation at @p data.
[[nodiscard]] inline std::uint32_t fnv1a32_bytes(
    const void* data, std::size_t size,
    std::uint32_t hash = kFnv1a32OffsetBasis) noexcept {
    return fnv1a32_bytes(static_cast<const unsigned char*>(data), size, hash);
}

/// FNV-1a 32-bit over the characters of @p text, each taken as an unsigned
/// byte. No terminator is hashed.
[[nodiscard]] constexpr std::uint32_t fnv1a32(
    std::string_view text, std::uint32_t hash = kFnv1a32OffsetBasis) noexcept {
    for (const char c : text) {
        hash ^= static_cast<unsigned char>(c);
        hash *= kFnv1a32Prime;
    }
    return hash;
}

// Published FNV-1a test vectors (Fowler/Noll/Vo reference: "", "a", "foobar").
static_assert(kFnv1a64OffsetBasis == 0xcbf29ce484222325ull);
static_assert(kFnv1a64Prime == 0x100000001b3ull);
static_assert(kFnv1a32OffsetBasis == 0x811c9dc5u);
static_assert(kFnv1a32Prime == 0x01000193u);
static_assert(fnv1a64("") == 0xcbf29ce484222325ull);
static_assert(fnv1a64("a") == 0xaf63dc4c8601ec8cull);
static_assert(fnv1a64("foobar") == 0x85944171f73967e8ull);
static_assert(fnv1a32("") == 0x811c9dc5u);
static_assert(fnv1a32("a") == 0xe40c292cu);
static_assert(fnv1a32("foobar") == 0xbf9cf968u);
// Continuing from a prior hash equals hashing the concatenation.
static_assert(fnv1a64("bar", fnv1a64("foo")) == fnv1a64("foobar"));
static_assert(fnv1a32("bar", fnv1a32("foo")) == fnv1a32("foobar"));

}  // namespace vitreo
