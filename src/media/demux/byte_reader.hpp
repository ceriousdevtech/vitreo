// SPDX-License-Identifier: LGPL-2.1-only

/// @file byte_reader.hpp
/// @brief Bounded big/little-endian cursor over a byte span. Every read is
/// checked against the end: a read past it sets fail() and returns 0, so a
/// parser never touches memory past a box (the "damaged or hostile files"
/// review focus) and checks fail() once per structure.

#pragma once

#include <vitreo/common.hpp>

#include <algorithm>
#include <span>

namespace vitreo::media::demux {

class ByteReader {
public:
    ByteReader() = default;
    explicit ByteReader(std::span<const u8> b) : m_b(b) {}

    [[nodiscard]] usize pos() const { return m_pos; }
    [[nodiscard]] usize size() const { return m_b.size(); }
    [[nodiscard]] usize left() const { return m_pos <= m_b.size() ? m_b.size() - m_pos : 0; }
    [[nodiscard]] bool fail() const { return m_fail; }
    [[nodiscard]] bool has(usize n) const { return !m_fail && n <= left(); }
    void seek(usize p) {
        if (p > m_b.size()) m_fail = true, m_pos = m_b.size();
        else m_pos = p;
    }
    void skip(usize n) {
        if (!has(n)) m_fail = true, m_pos = m_b.size();
        else m_pos += n;
    }
    [[nodiscard]] std::span<const u8> bytes(usize n) {
        if (!has(n)) {
            m_fail = true;
            m_pos = m_b.size();
            return {};
        }
        auto s = m_b.subspan(m_pos, n);
        m_pos += n;
        return s;
    }
    [[nodiscard]] std::span<const u8> rest() const { return m_b.subspan(std::min(m_pos, m_b.size())); }
    [[nodiscard]] u8 u8_() { return static_cast<u8>(be(1)); }
    [[nodiscard]] u16 be16() { return static_cast<u16>(be(2)); }
    [[nodiscard]] u32 be24() { return static_cast<u32>(be(3)); }
    [[nodiscard]] u32 be32() { return static_cast<u32>(be(4)); }
    [[nodiscard]] u64 be64() { return be(8); }
    [[nodiscard]] u16 le16() { return static_cast<u16>(le(2)); }
    [[nodiscard]] u32 le32() { return static_cast<u32>(le(4)); }

private:
    u64 be(usize n) {
        if (!has(n)) {
            m_fail = true;
            m_pos = m_b.size();
            return 0;
        }
        u64 v = 0;
        for (usize i = 0; i < n; ++i) v = (v << 8) | m_b[m_pos + i];
        m_pos += n;
        return v;
    }
    u64 le(usize n) {
        if (!has(n)) {
            m_fail = true;
            m_pos = m_b.size();
            return 0;
        }
        u64 v = 0;
        for (usize i = n; i-- > 0;) v = (v << 8) | m_b[m_pos + i];
        m_pos += n;
        return v;
    }

    std::span<const u8> m_b;
    usize m_pos{0};
    bool m_fail{false};
};

constexpr u32 fourcc(const char (&s)[5]) {
    return (u32{static_cast<u8>(s[0])} << 24) | (u32{static_cast<u8>(s[1])} << 16) |
           (u32{static_cast<u8>(s[2])} << 8) | u32{static_cast<u8>(s[3])};
}

}  // namespace vitreo::media::demux
