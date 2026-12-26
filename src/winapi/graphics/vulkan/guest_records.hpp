// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"

#include <vitreo/common.hpp>

#include <algorithm>
#include <cstring>
#include <limits>
#include <vector>

/// @file guest_records.hpp
/// @brief Reading arrays of guest structures with one address translation.

namespace vitreo::winapi::vulkan_args {

/// `bytes` of guest memory, translated once: vkUpdateDescriptorSets reads a
/// VkWriteDescriptorSet and a descriptor info per descriptor, thousands per
/// frame. In place when they lie in one mapping, else copied to `copy`. Null
/// when any of them is not readable. Another guest thread may write them
/// meanwhile, so each field is read once.
[[nodiscard]] inline const Byte* guest_bytes(Marshaler& m, GuestAddr at, u64 bytes, std::vector<Byte>& copy) {
    const u64 limit = m.cpu_is_64bit() ? std::numeric_limits<u64>::max() : std::numeric_limits<u32>::max();
    if (!at || !bytes || at > limit || bytes - 1 > limit - at) return nullptr;
    if (const Byte* host = m.memory().host_ptr(at, static_cast<usize>(bytes))) return host;
    // Two mappings, or a count that no array has: read in pieces, so that the
    // latter ends at the first byte not mapped and not in an allocation of its
    // size.
    constexpr u64 kPiece = 64 * 1024;
    copy.clear();
    while (copy.size() < bytes) {
        const usize done = copy.size();
        const usize piece = static_cast<usize>(std::min(kPiece, bytes - done));
        copy.resize(done + piece);
        if (!m.memory().read_bytes(at + done, copy.data() + done, piece).is_ok()) return nullptr;
    }
    return copy.data();
}

/// The members of one guest structure in host memory (guest_bytes), in the
/// layout of an x64 (`wide`) or an x86 program.
struct GuestRecord {
    const Byte* base;
    bool wide;

    [[nodiscard]] u32 word(vulkan_instance_layout::Offset member) const { return at<u32>(member(wide)); }
    [[nodiscard]] u64 handle(vulkan_instance_layout::Offset member) const { return at<u64>(member(wide)); }
    [[nodiscard]] GuestAddr pointer(vulkan_instance_layout::Offset member) const {
        return wide ? at<u64>(member(true)) : at<u32>(member(false));
    }
    /// A structure that is a member of this one.
    [[nodiscard]] GuestRecord inner(vulkan_instance_layout::Offset member) const { return {base + member(wide), wide}; }

private:
    template <class T>
    [[nodiscard]] T at(unsigned offset) const {
        T value;
        std::memcpy(&value, base + offset, sizeof(T));
        return value;
    }
};

} // namespace vitreo::winapi::vulkan_args
