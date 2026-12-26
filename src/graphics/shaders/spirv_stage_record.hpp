// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/common.hpp>

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

/// @file spirv_stage_record.hpp
/// @brief One stage's outputs in a buffer, for the next stage of an emulated
///        geometry or tessellation pipeline to read.
///
/// A record is a run of 16-byte slots: one per interface Location it holds
/// (each component a 32-bit word at its Component), then Position,
/// (PointSize, Layer, ViewportIndex, PrimitiveId), and two slots each of
/// ClipDistance and CullDistance. Producer and consumer both address it by
/// Location and Component, which is how the interface matches (Vulkan spec
/// "Location and Component Assignment", "Interface Matching").

namespace vitreo::graphics {

/// The most clip or cull distances a record holds (maxClipDistances,
/// maxCullDistances).
inline constexpr u32 kStageMaxDistances = 8;

struct StageRecordLayout {
    /// The Locations held, ascending: Location locations[i] is slot i.
    std::vector<u32> locations;
    bool position{false};
    bool misc{false};
    bool clip{false};
    bool cull{false};

    /// Every Location below @p end, and every built-in.
    [[nodiscard]] static StageRecordLayout whole(u32 end) {
        StageRecordLayout layout{{}, true, true, true, true};
        for (u32 location = 0; location < end; ++location) layout.locations.push_back(location);
        return layout;
    }

    [[nodiscard]] std::optional<u32> location_slot(u32 location) const {
        const auto found = std::lower_bound(locations.begin(), locations.end(), location);
        if (found == locations.end() || *found != location) return std::nullopt;
        return static_cast<u32>(found - locations.begin());
    }
    [[nodiscard]] u32 position_slot() const { return static_cast<u32>(locations.size()); }
    /// x PointSize, y Layer, z ViewportIndex, w PrimitiveId.
    [[nodiscard]] u32 misc_slot() const { return position_slot() + (position ? 1u : 0u); }
    [[nodiscard]] u32 clip_slot() const { return misc_slot() + (misc ? 1u : 0u); }
    [[nodiscard]] u32 cull_slot() const { return clip_slot() + (clip ? 2u : 0u); }
    [[nodiscard]] u32 slots() const { return cull_slot() + (cull ? 2u : 0u); }
    [[nodiscard]] u32 bytes() const { return slots() * 16; }
};

struct StageRewriteResult {
    std::vector<u32> words;
    std::string failure;
    [[nodiscard]] bool valid() const noexcept { return !words.empty(); }
};

} // namespace vitreo::graphics
