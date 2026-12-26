// SPDX-License-Identifier: LGPL-2.1-only

/// @file api_set_namespace.cpp
/// @brief See api_set_namespace.hpp.

#include "core/pe/imports/api_set_namespace.hpp"

#include <algorithm>
#include <cstring>
#include <string_view>

namespace vitreo::pe {

namespace {

struct Contract {
    u32 flags;
    std::string_view name;
    u32 hashed_chars;
    /// "importer=host;importer=host"; the first importer is empty.
    std::string_view values;
};

constexpr Contract kContracts[] = {
#include "core/pe/imports/api_set_schema_generated.inc"
};

constexpr u32 kVersion = 6;
constexpr u32 kHashFactor = 31;
constexpr u32 kHeaderSize = 28;
constexpr u32 kEntryOffset = 152;
constexpr u32 kEntrySize = 24;
constexpr u32 kValueSize = 20;
constexpr u32 kHashSize = 8;

void put32(std::vector<u8>& out, usize at, u32 value) {
    std::memcpy(out.data() + at, &value, sizeof(value));
}

/// Append @p text as UTF-16 (the table is ASCII) and return its offset.
u32 append_utf16(std::vector<u8>& out, std::string_view text) {
    const u32 at = static_cast<u32>(out.size());
    for (const char c : text) {
        out.push_back(static_cast<u8>(c));
        out.push_back(0);
    }
    return at;
}

}  // namespace

std::vector<u8> build_api_set_namespace() {
    const u32 count = static_cast<u32>(std::size(kContracts));
    const u32 hash_offset = kEntryOffset + count * kEntrySize;
    std::vector<u8> out(hash_offset + count * kHashSize, 0);

    struct Hashed { u32 hash; u32 index; };
    std::vector<Hashed> hashes;
    hashes.reserve(count);

    for (u32 i = 0; i < count; ++i) {
        const Contract& contract = kContracts[i];
        u32 hash = 0;
        for (u32 c = 0; c < contract.hashed_chars && c < contract.name.size(); ++c) {
            hash = hash * kHashFactor + static_cast<u8>(contract.name[c]);
        }
        hashes.push_back({hash, i});

        // Split "importer=host;importer=host".
        struct Value { std::string_view importer, host; };
        std::vector<Value> values;
        std::string_view rest = contract.values;
        while (true) {
            const usize end = rest.find(';');
            const std::string_view one = rest.substr(0, end);
            const usize eq = one.find('=');
            values.push_back({one.substr(0, eq),
                              eq == std::string_view::npos ? std::string_view{}
                                                           : one.substr(eq + 1)});
            if (end == std::string_view::npos) break;
            rest.remove_prefix(end + 1);
        }

        const u32 name_offset = append_utf16(out, contract.name);
        // Value entries are 4-byte aligned like every other structure here.
        while (out.size() % 4 != 0) out.push_back(0);
        const u32 value_offset = static_cast<u32>(out.size());
        out.resize(out.size() + values.size() * kValueSize, 0);
        for (usize v = 0; v < values.size(); ++v) {
            const u32 importer_offset =
                values[v].importer.empty() ? 0u : append_utf16(out, values[v].importer);
            const u32 host_offset =
                values[v].host.empty() ? 0u : append_utf16(out, values[v].host);
            const usize at = value_offset + v * kValueSize;
            put32(out, at + 0, 0);
            put32(out, at + 4, importer_offset);
            put32(out, at + 8, static_cast<u32>(values[v].importer.size() * 2));
            put32(out, at + 12, host_offset);
            put32(out, at + 16, static_cast<u32>(values[v].host.size() * 2));
        }
        while (out.size() % 4 != 0) out.push_back(0);

        const usize entry = kEntryOffset + i * kEntrySize;
        put32(out, entry + 0, contract.flags);
        put32(out, entry + 4, name_offset);
        put32(out, entry + 8, static_cast<u32>(contract.name.size() * 2));
        put32(out, entry + 12, contract.hashed_chars * 2);
        put32(out, entry + 16, value_offset);
        put32(out, entry + 20, static_cast<u32>(values.size()));
    }

    std::stable_sort(hashes.begin(), hashes.end(),
                     [](const Hashed& a, const Hashed& b) { return a.hash < b.hash; });
    for (u32 i = 0; i < count; ++i) {
        put32(out, hash_offset + i * kHashSize, hashes[i].hash);
        put32(out, hash_offset + i * kHashSize + 4, hashes[i].index);
    }

    put32(out, 0, kVersion);
    put32(out, 4, static_cast<u32>(out.size()));
    put32(out, 8, 0);  // Flags
    put32(out, 12, count);
    put32(out, 16, kEntryOffset);
    put32(out, 20, hash_offset);
    put32(out, 24, kHashFactor);
    static_assert(kHeaderSize <= kEntryOffset);
    return out;
}

}  // namespace vitreo::pe
