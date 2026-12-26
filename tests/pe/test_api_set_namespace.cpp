// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_api_set_namespace.cpp
/// @brief The API_SET_NAMESPACE behind PEB.ApiSetMap
///        (tests/oracle_data/api_set_schema_probe64.expected).

#include "core/pe/imports/api_set_namespace.hpp"

#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <string_view>

using namespace vitreo;

namespace {

u32 u32_at(const std::vector<u8>& bytes, usize at) {
    u32 value = 0;
    std::memcpy(&value, bytes.data() + at, sizeof(value));
    return value;
}

std::string text_at(const std::vector<u8>& bytes, u32 offset, u32 length) {
    std::string out;
    for (u32 i = 0; i < length; i += 2) out.push_back(static_cast<char>(bytes[offset + i]));
    return out;
}

/// Resolve a contract the way the loader does: hash the name up to its last
/// hyphen, binary-search the hash table, compare the hashed part.
std::string resolve(const std::vector<u8>& ns, std::string_view contract) {
    const u32 count = u32_at(ns, 12), entries = u32_at(ns, 16), hashes = u32_at(ns, 20);
    const u32 factor = u32_at(ns, 24);
    const std::string_view hashed = contract.substr(0, contract.rfind('-'));
    u32 hash = 0;
    for (const char c : hashed) hash = hash * factor + static_cast<u8>(c);
    u32 low = 0, high = count;
    while (low < high) {
        const u32 mid = (low + high) / 2;
        if (u32_at(ns, hashes + mid * 8) < hash) low = mid + 1; else high = mid;
    }
    for (u32 i = low; i < count && u32_at(ns, hashes + i * 8) == hash; ++i) {
        const u32 entry = entries + u32_at(ns, hashes + i * 8 + 4) * 24;
        if (text_at(ns, u32_at(ns, entry + 4), u32_at(ns, entry + 12)) != hashed) continue;
        const u32 value = u32_at(ns, entry + 16);
        return text_at(ns, u32_at(ns, value + 12), u32_at(ns, value + 16));
    }
    return "<missing>";
}

}  // namespace

TEST(ApiSetNamespaceTest, HeaderMatchesWindows) {
    const std::vector<u8> ns = pe::build_api_set_namespace();
    ASSERT_GE(ns.size(), 152u);
    EXPECT_EQ(u32_at(ns, 0), 6u);            // Version
    EXPECT_EQ(u32_at(ns, 4), ns.size());     // Size
    EXPECT_EQ(u32_at(ns, 8), 0u);            // Flags
    EXPECT_GT(u32_at(ns, 12), 500u);         // Count
    EXPECT_EQ(u32_at(ns, 16), 152u);         // EntryOffset
    EXPECT_GE(u32_at(ns, 20), 152u + u32_at(ns, 12) * 24u);  // hashes after the entries
    EXPECT_EQ(u32_at(ns, 24), 31u);          // HashFactor
}

TEST(ApiSetNamespaceTest, HashTableIsSortedAndReachesEveryEntry) {
    const std::vector<u8> ns = pe::build_api_set_namespace();
    const u32 count = u32_at(ns, 12), entries = u32_at(ns, 16), hashes = u32_at(ns, 20);
    std::vector<bool> seen(count, false);
    for (u32 i = 0; i < count; ++i) {
        if (i != 0) EXPECT_LE(u32_at(ns, hashes + (i - 1) * 8), u32_at(ns, hashes + i * 8));
        const u32 index = u32_at(ns, hashes + i * 8 + 4);
        ASSERT_LT(index, count);
        seen[index] = true;
        const u32 entry = entries + index * 24;
        // Every offset stays inside the namespace.
        EXPECT_LE(u32_at(ns, entry + 4) + u32_at(ns, entry + 8), ns.size());
        EXPECT_LE(u32_at(ns, entry + 12), u32_at(ns, entry + 8));
        EXPECT_GE(u32_at(ns, entry + 20), 1u);
        EXPECT_LE(u32_at(ns, entry + 16) + u32_at(ns, entry + 20) * 20u, ns.size());
    }
    for (u32 i = 0; i < count; ++i) EXPECT_TRUE(seen[i]) << i;
}

TEST(ApiSetNamespaceTest, ContractsResolveToTheirWindowsHosts) {
    const std::vector<u8> ns = pe::build_api_set_namespace();
    EXPECT_EQ(resolve(ns, "api-ms-win-core-processthreads-l1-1-0"), "kernel32.dll");
    EXPECT_EQ(resolve(ns, "api-ms-win-crt-runtime-l1-1-0"), "ucrtbase.dll");
    EXPECT_EQ(resolve(ns, "api-ms-win-appmodel-identity-l1-2-0"), "kernel.appcore.dll");
    // The version suffix after the last hyphen does not take part.
    EXPECT_EQ(resolve(ns, "api-ms-win-crt-runtime-l1-1-9"), "ucrtbase.dll");
    EXPECT_EQ(resolve(ns, "api-ms-win-no-such-contract-l1-1-0"), "<missing>");
}
