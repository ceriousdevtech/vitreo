// SPDX-License-Identifier: LGPL-2.1-only

/// @file reorder_queue.hpp
/// @brief Output reordering for decoders whose host API returns pictures in
/// decode order: a picture is due once more than `depth` pictures are held
/// (H.264 C.4.5.3 "bumping" with max_num_reorder_frames / HEVC
/// sps_max_num_reorder_pics), in presentation order. Equal PTS keep
/// insertion order.

#pragma once

#include <vitreo/common.hpp>

#include <map>
#include <optional>
#include <utility>

namespace vitreo::media::codec {

template <class T>
class ReorderQueue {
public:
    void push(T v, i64 pts) { m_items.emplace(pts, std::move(v)); }
    /// The smallest-PTS item when more than depth items are held.
    std::optional<T> pop_if_due() {
        if (m_items.size() <= m_depth) return std::nullopt;
        return pop_any();
    }
    /// The smallest-PTS item regardless of depth (draining).
    std::optional<T> pop_any() {
        if (m_items.empty()) return std::nullopt;
        auto it = m_items.begin();
        T v = std::move(it->second);
        m_items.erase(it);
        return v;
    }
    [[nodiscard]] bool due() const { return m_items.size() > m_depth; }
    void set_depth(u32 d) { m_depth = d; }
    [[nodiscard]] u32 depth() const { return m_depth; }
    [[nodiscard]] usize size() const { return m_items.size(); }
    [[nodiscard]] bool empty() const { return m_items.empty(); }
    void clear() { m_items.clear(); }

private:
    std::multimap<i64, T> m_items;
    u32 m_depth{0};
};

}  // namespace vitreo::media::codec
