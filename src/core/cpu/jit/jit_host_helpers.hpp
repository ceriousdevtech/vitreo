#pragma once

/// @file jit_host_helpers.hpp
/// @brief Stable IDs for the host helpers emitted code calls
/// (jit_host_helpers.def), so a translation image can call them through
/// JitContext::host_helpers instead of baking a per-process address.

#include <vitreo/types.hpp>

namespace vitreo::cpu::jit {

enum class HostHelperId : u32 {
#define VITREO_HOST_HELPER(name) name,
#include "jit_host_helpers.def"
#undef VITREO_HOST_HELPER
    Count
};

inline constexpr u32 kHostHelperCount = static_cast<u32>(HostHelperId::Count);

/// Bumped whenever a listed helper's arguments or results change: images
/// built against the old ABI must not call the new helper.
inline constexpr u32 kHostHelperAbiVersion = 1;

/// The helpers' addresses in this process, in ID order.
[[nodiscard]] const void* const* host_helper_table() noexcept;

/// The ID of the helper at @p address, or kHostHelperCount when it is not
/// listed.
[[nodiscard]] u32 host_helper_id(u64 address) noexcept;

/// Names of the listed helpers in ID order plus kHostHelperAbiVersion,
/// hashed to a nonzero u32: what a translation image was emitted against.
[[nodiscard]] u32 host_helper_list_hash() noexcept;

/// TEST-ONLY: make host_helper_list_hash() return @p hash (0: the real one).
void set_host_helper_list_hash_for_test(u32 hash) noexcept;

}  // namespace vitreo::cpu::jit
