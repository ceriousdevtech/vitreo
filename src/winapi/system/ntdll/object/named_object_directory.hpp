// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file named_object_directory.hpp
/// @brief BaseNamedObjects kind registry for cross-type collisions.
///
/// Learn (CreateFileMappingW / CreateEventW / …): names of events, mutexes,
/// semaphores, waitable timers, jobs, and file mappings share one namespace.
/// Creating a mapping whose name already belongs to another kind fails with
/// ERROR_INVALID_HANDLE (Windows sec_attrs_probe).

#include <vitreo/common.hpp>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vitreo::winapi {

enum class NamedObjectKind : u8 {
    FileMapping = 1,
    Event,
    Mutex,
    Semaphore,
    WaitableTimer,
    Job,
    /// A DXGI shared resource's name (IDXGIResource1::CreateSharedHandle).
    SharedResource,
};

/// Returns true when @p name is already registered as a *different* kind.
[[nodiscard]] bool named_object_kind_conflict(std::string_view name,
                                              NamedObjectKind want) noexcept;

/// Register @p name as @p kind. Fails (returns false) on cross-type conflict.
/// Same-kind re-registration is a no-op success (caller handles ALREADY_EXISTS).
[[nodiscard]] bool named_object_register(std::string_view name,
                                         NamedObjectKind kind) noexcept;

enum class NamedObjectClaim { Acquired, Absent, OtherKind, Failure };
/// Acquire a local hold on the typed name. Open-only claims do not create it.
[[nodiscard]] NamedObjectClaim named_object_claim(std::string_view name,
                                                 NamedObjectKind kind,
                                                 bool create) noexcept;

/// Drop the registration when the last live object of that name/kind is gone.
void named_object_unregister(std::string_view name,
                             NamedObjectKind kind) noexcept;

/// True when @p name is registered as any kind.
[[nodiscard]] bool named_object_exists(std::string_view name) noexcept;

/// Every registered name and its kind (NtQueryDirectoryObject).
[[nodiscard]] std::vector<std::pair<std::string, NamedObjectKind>> named_objects_snapshot();

/// Strip Local\ the same way CreateFileMapping / sync creators do.
[[nodiscard]] std::string normalize_named_object_name(std::string name);

}  // namespace vitreo::winapi
