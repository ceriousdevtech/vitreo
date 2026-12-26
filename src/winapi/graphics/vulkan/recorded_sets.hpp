// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file recorded_sets.hpp
/// @brief The descriptor sets one command buffer has recorded, each once.

#include <vitreo/common.hpp>

#include <algorithm>
#include <vector>

namespace vitreo::winapi::inline vulkan {

/// Every vkCmdBindDescriptorSets notes its sets here, and every submission
/// walks them. Both lists keep their memory from recording to recording.
template <typename Set>
class RecordedSets {
public:
    struct Use {
        Set* set;
        u64 handle;
        /// The set's generation when it was first recorded: a set written
        /// since makes the command buffer invalid (spec "Command Buffer
        /// Lifecycle").
        u64 generation;
    };

    /// Notes a use of @p set; returns the generation of its first.
    u64 add(Set* set, u64 handle, u64 generation) {
        if (2 * (m_uses.size() + 1) > m_index.size()) grow();
        u32& known = m_index[place_of(handle)];
        if (known != 0) return m_uses[known - 1].generation;
        m_uses.push_back({set, handle, generation});
        known = static_cast<u32>(m_uses.size());
        return generation;
    }
    void clear() {
        m_uses.clear();
        std::ranges::fill(m_index, 0u);
    }
    [[nodiscard]] auto begin() const { return m_uses.begin(); }
    [[nodiscard]] auto end() const { return m_uses.end(); }

private:
    /// Where @p handle is in m_index, or the empty place it would take.
    [[nodiscard]] usize place_of(u64 handle) const {
        // Handles count up in both halves (stable_handle_table.hpp), so their
        // sum already spreads.
        const usize mask = m_index.size() - 1;
        usize at = static_cast<usize>(handle + (handle >> 32)) & mask;
        while (m_index[at] != 0 && m_uses[m_index[at] - 1].handle != handle) at = (at + 1) & mask;
        return at;
    }
    void grow() {
        m_index.assign(std::max<usize>(64, 2 * m_index.size()), 0u);
        for (usize i = 0; i < m_uses.size(); ++i) m_index[place_of(m_uses[i].handle)] = static_cast<u32>(i + 1);
    }

    std::vector<Use> m_uses;
    /// Open addressing, a power of two and at most half full: 1 + the index of
    /// a use, 0 where there is none.
    std::vector<u32> m_index;
};

} // namespace vitreo::winapi::vulkan
