// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#include "jit_host_helpers.hpp"

#include "jit_helpers.hpp"
#include "ir/ir_emit_internal.hpp"  // jit_ir_divide, jit_ir_flags_image/_install

#include <vitreo/hash.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <utility>

namespace vitreo::cpu::jit {

namespace {

const std::array<const void*, kHostHelperCount>& table() noexcept {
    static const std::array<const void*, kHostHelperCount> t = {
#define VITREO_HOST_HELPER(name) reinterpret_cast<const void*>(&name),
#include "jit_host_helpers.def"
#undef VITREO_HOST_HELPER
    };
    return t;
}

/// (address, id), sorted by address, for host_helper_id.
const std::array<std::pair<u64, u32>, kHostHelperCount>& by_address() noexcept {
    static const auto sorted = [] {
        std::array<std::pair<u64, u32>, kHostHelperCount> out{};
        for (u32 i = 0; i < kHostHelperCount; ++i) {
            out[i] = {reinterpret_cast<u64>(table()[i]), i};
        }
        std::sort(out.begin(), out.end());
        return out;
    }();
    return sorted;
}

constexpr const char* kNames[] = {
#define VITREO_HOST_HELPER(name) #name,
#include "jit_host_helpers.def"
#undef VITREO_HOST_HELPER
};
static_assert(std::size(kNames) == kHostHelperCount);

std::atomic<u32> g_hash_for_test{0};

}  // namespace

const void* const* host_helper_table() noexcept { return table().data(); }

u32 host_helper_id(u64 address) noexcept {
    const auto& v = by_address();
    const auto it = std::lower_bound(v.begin(), v.end(), std::pair<u64, u32>{address, 0});
    return it != v.end() && it->first == address ? it->second : kHostHelperCount;
}

u32 host_helper_list_hash() noexcept {
    if (const u32 forced = g_hash_for_test.load(std::memory_order_relaxed)) return forced;
    static const u32 hash = [] {
        u32 h = kFnv1a32OffsetBasis;
        for (const char* n : kNames) {
            h = fnv1a32_bytes(n, std::strlen(n) + 1, h);  // with the NUL: names stay delimited
        }
        const u32 abi = kHostHelperAbiVersion;
        h = fnv1a32_bytes(&abi, sizeof abi, h);
        return h | 1u;
    }();
    return hash;
}

void set_host_helper_list_hash_for_test(u32 hash) noexcept {
    g_hash_for_test.store(hash, std::memory_order_relaxed);
}

}  // namespace vitreo::cpu::jit
