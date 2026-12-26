// SPDX-License-Identifier: LGPL-2.1-only

/// @file named_object_directory.cpp
/// @brief Named kernel-object kinds and their capsule-scoped IPC anchors.

#include "named_object_directory.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/shared_memory.hpp"

#include <mutex>
#include <unordered_map>

namespace vitreo::winapi {
namespace {

struct Registration {
    NamedObjectKind kind;
    std::shared_ptr<ipc::SharedMemory> anchor;
};

std::mutex g_mu;
std::unordered_map<std::string, Registration> g_kinds;

std::shared_ptr<ipc::SharedMemory> lookup_anchor(std::string_view name,
                                                 bool create,
                                                 NamedObjectKind kind) {
    // Guest object names cannot contain a NUL. Keep this anchor separate
    // from guest-visible section names and preserve the Global\ prefix.
    constexpr char prefix[] = "\0BaseNamedObjects:";
    std::string key(prefix, sizeof(prefix) - 1);
    key.append(name);
    return ipc::SharedMemory::create_control(key, 1, create, static_cast<u32>(kind));
}

}  // namespace

std::string normalize_named_object_name(std::string name) {
    constexpr std::string_view kLocal = "Local\\";
    if (name.size() >= kLocal.size() &&
        name.compare(0, kLocal.size(), kLocal) == 0) {
        name.erase(0, kLocal.size());
    }
    return name;
}

bool named_object_exists(std::string_view name) noexcept {
    if (name.empty()) return false;
    std::lock_guard lock(g_mu);
    return g_kinds.contains(std::string(name)) ||
           (ipc::ipc_enabled() && lookup_anchor(name, false, NamedObjectKind::Job));
}

std::vector<std::pair<std::string, NamedObjectKind>> named_objects_snapshot() {
    std::lock_guard lock(g_mu);
    std::vector<std::pair<std::string, NamedObjectKind>> result;
    result.reserve(g_kinds.size());
    for (const auto& [name, registration] : g_kinds) {
        result.emplace_back(name, registration.kind);
    }
    return result;
}

bool named_object_kind_conflict(std::string_view name,
                                NamedObjectKind want) noexcept {
    if (name.empty()) return false;
    std::lock_guard lock(g_mu);
    auto it = g_kinds.find(std::string(name));
    if (it != g_kinds.end()) return it->second.kind != want;
    if (!ipc::ipc_enabled()) return false;
    const auto anchor = lookup_anchor(name, false, want);
    return anchor && anchor->control_tag() != static_cast<u32>(want);
}

bool named_object_register(std::string_view name,
                           NamedObjectKind kind) noexcept {
    return named_object_claim(name, kind, true) == NamedObjectClaim::Acquired;
}

NamedObjectClaim named_object_claim(std::string_view name, NamedObjectKind kind,
                                   bool create) noexcept {
    if (name.empty()) return NamedObjectClaim::Acquired;
    std::lock_guard lock(g_mu);
    std::string key(name);
    const auto old = g_kinds.find(key);
    if (old != g_kinds.end()) {
        return old->second.kind == kind ? NamedObjectClaim::Acquired : NamedObjectClaim::OtherKind;
    }
    std::shared_ptr<ipc::SharedMemory> anchor;
    if (ipc::ipc_enabled()) {
        anchor = lookup_anchor(name, create, kind);
        if (!anchor) return create ? NamedObjectClaim::Failure : NamedObjectClaim::Absent;
        if (anchor->control_tag() != static_cast<u32>(kind)) return NamedObjectClaim::OtherKind;
    } else if (!create) {
        return NamedObjectClaim::Absent;
    }
    g_kinds.emplace(std::move(key), Registration{kind, std::move(anchor)});
    return NamedObjectClaim::Acquired;
}

void named_object_unregister(std::string_view name,
                             NamedObjectKind kind) noexcept {
    if (name.empty()) return;
    std::lock_guard lock(g_mu);
    auto it = g_kinds.find(std::string(name));
    if (it != g_kinds.end() && it->second.kind == kind) {
        g_kinds.erase(it);
    }
}

}  // namespace vitreo::winapi
