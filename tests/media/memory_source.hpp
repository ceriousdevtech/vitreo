// SPDX-License-Identifier: LGPL-2.1-only

/// @file memory_source.hpp
/// @brief Test media::IByteSource over a byte vector: optional
/// non-seekable (reads behind the furthest position fail), unknown length,
/// and a per-read cap (short reads).

#pragma once

#include "media/contracts/demuxer.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

namespace vitreo::mediatest {

class MemorySource final : public media::IByteSource {
public:
    explicit MemorySource(const std::vector<u8>& b, bool seekable = true, bool known_length = true, usize cap = 0)
        : m_b(b), m_seekable(seekable), m_known(known_length), m_cap(cap) {}
    media::DemuxStatus read_at(u64 offset, std::span<u8> out, usize& got) override {
        got = 0;
        if (!m_seekable && offset < m_pos) return media::DemuxStatus::NotSeekable;
        ++reads;
        if (offset >= m_b.size()) return media::DemuxStatus::EndOfData;
        usize n = std::min<usize>(out.size(), m_b.size() - static_cast<usize>(offset));
        if (m_cap) n = std::min(n, m_cap);
        std::memcpy(out.data(), m_b.data() + offset, n);
        got = n;
        m_pos = std::max<u64>(m_pos, offset + n);
        return media::DemuxStatus::Ok;
    }
    std::optional<u64> length() override {
        if (!m_known) return std::nullopt;
        return m_b.size();
    }
    bool seekable() const override { return m_seekable; }
    usize reads{0};

private:
    const std::vector<u8>& m_b;
    bool m_seekable, m_known;
    usize m_cap;
    u64 m_pos{0};
};

}  // namespace vitreo::mediatest
