// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file metal_cache_upkeep.hpp
/// @brief Keeps room in Metal's on-disk compiler cache of a guest.
///
/// Metal keeps what it compiled for an app below the user's cache directory,
/// named by the bundle identifier: `<id>/com.apple.metal/<n>/libraries.data`
/// (source to AIR) and `<gpu>_<n>/functions.data` (AIR to GPU code). Measured
/// on macOS 26: such a file stops growing once it has passed 1 GiB, and
/// nothing is ever dropped from it. Every new version of a program's shaders, and
/// of Vitreo's translation of them, leaves its predecessors in there, so a
/// large game ends up compiling its current ones again at every start.
///
/// The functions are then dropped, and the program's next start compiles them
/// once. The libraries are dropped only once Vitreo keeps them itself
/// (graphics/shaders/translation_cache.hpp, metal_libraries).
///
/// A program that creates every pipeline it might ever draw fills the file
/// within minutes, mostly with pipelines it never draws. The last quarter is
/// for those it does: what nobody has asked for is compiled only below that
/// (metal_cache_has_spare_room). A file that was begun by another version of
/// the translator holds texts this one does not make, so it is started over
/// from there on.

#include <vitreo/common.hpp>

#include <string>

namespace vitreo::platform {

inline constexpr u64 kMetalCacheFullBytes = u64{1} << 30;

/// Of a file that is full at @p full_bytes, what may hold pipelines nobody has
/// asked for.
[[nodiscard]] constexpr u64 metal_cache_spare_bytes(u64 full_bytes) { return full_bytes / 4 * 3; }

/// Which version of the translator began the functions of a cache: a small
/// file of Vitreo's own, outside Metal's directory.
struct MetalCacheMark {
    std::string path;        ///< "": not known, and not kept
    std::string translator;  ///< this version
};

/// This process's own cache, when it runs in a guest's app bundle. Before
/// anything has used Metal. @p translator names this version of the shader
/// translator.
void drop_full_metal_cache(const std::string& translator);

/// The same for the cache in @p directory (`.../com.apple.metal`). Returns
/// the bytes freed. @p libraries_kept: Vitreo has them itself.
u64 drop_full_metal_cache(const std::string& directory, bool libraries_kept,
                          u64 full_bytes = kMetalCacheFullBytes, const MetalCacheMark& mark = {});

/// Whether this process's own cache still takes pipelines nobody has asked
/// for. Looks at the file at most every two seconds, on the calling thread.
[[nodiscard]] bool metal_cache_has_spare_room();

/// The same for the cache in @p directory, now.
[[nodiscard]] bool metal_cache_has_spare_room(const std::string& directory,
                                              u64 full_bytes = kMetalCacheFullBytes);

}  // namespace vitreo::platform
