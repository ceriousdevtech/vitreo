#pragma once

/// @file heap_slabs.hpp
/// @brief The slabs of a guest heap and what is known of each block in them

#include <vitreo/common.hpp>

#include <algorithm>
#include <bit>
#include <vector>

namespace vitreo::winapi::inline ntdll {

/// A program holds up to a million heap blocks, so a block's record is eight
/// bytes, stored in the order of the addresses. The records carry no address:
/// each slab marks where its blocks start, one bit per 16 bytes, and counts
/// the starts before every 1024 bytes. The number of starts before an address
/// is the number of its record.
class HeapSlabs {
public:
    static constexpr u64 kUnit = 16;

    struct Block {
        u32 committed_size;
        u32 requested_size : 31;
        u32 in_use : 1;
    };

    struct Slab {
        u64 base;    ///< Guest address (from VirtualAlloc)
        u64 size;    ///< Total committed size
        u64 offset;  ///< Next free byte (bump pointer)

    private:
        friend class HeapSlabs;
        struct Line {
            u64 starts{0};
            u32 before{0};
        };
        std::vector<Line> lines;
        std::vector<Block> blocks;
    };

    [[nodiscard]] bool empty() const noexcept { return m_slabs.empty(); }
    [[nodiscard]] usize size() const noexcept { return m_slabs.size(); }
    [[nodiscard]] const Slab& operator[](usize i) const noexcept { return m_slabs[i]; }
    [[nodiscard]] auto begin() const noexcept { return m_slabs.begin(); }
    [[nodiscard]] auto end() const noexcept { return m_slabs.end(); }

    /// The next blocks come from here; the first @p prefix bytes stay free.
    void add_slab(u64 base, u64 size, u64 prefix) {
        if (!m_slabs.empty()) {
            // The previous slab gets no further block.
            m_slabs.back().lines.shrink_to_fit();
            m_slabs.back().blocks.shrink_to_fit();
        }
        Slab slab;
        slab.base = base;
        slab.size = size;
        slab.offset = prefix;
        const Place place{base, static_cast<u32>(m_slabs.size())};
        m_places.insert(std::upper_bound(m_places.begin(), m_places.end(), place,
                                         [](const Place& a, const Place& b) {
                                             return a.base < b.base;
                                         }),
                        place);
        m_slabs.push_back(std::move(slab));
    }

    /// Whether the newest slab has room for @p size bytes.
    [[nodiscard]] bool fits(u64 size) const noexcept {
        return !m_slabs.empty() && size <= m_slabs.back().size - m_slabs.back().offset;
    }

    /// A block of @p committed bytes, a multiple of kUnit that fits(), at the
    /// end of the newest slab. Returns its address.
    u64 add_block(u64 committed, u64 requested) {
        Slab& slab = m_slabs.back();
        const u64 unit = slab.offset / kUnit;
        while (slab.lines.size() <= unit / 64) {
            slab.lines.push_back({0, static_cast<u32>(slab.blocks.size())});
        }
        slab.blocks.push_back({static_cast<u32>(committed), static_cast<u32>(requested) & 0x7FFFFFFFu, 1});
        slab.lines[unit / 64].starts |= u64{1} << (unit % 64);
        const u64 address = slab.base + slab.offset;
        slab.offset += committed;
        return address;
    }

    /// The block that starts at @p address, or null.
    [[nodiscard]] Block* find(u64 address) noexcept {
        // The last slab at or below the address. No branch depends on a
        // comparison: which slab comes next cannot be predicted.
        const Place* place = m_places.data();
        for (usize left = m_places.size(); left > 1;) {
            const usize half = left / 2;
            place += place[half].base <= address ? half : 0;
            left -= half;
        }
        if (m_places.empty() || address < place->base) return nullptr;
        Slab& slab = m_slabs[place->slab];
        const u64 offset = address - slab.base;
        if (offset >= slab.offset || offset % kUnit != 0) return nullptr;
        const u64 unit = offset / kUnit;
        if (unit / 64 >= slab.lines.size()) return nullptr;
        const Slab::Line& line = slab.lines[unit / 64];
        const u64 bit = u64{1} << (unit % 64);
        if ((line.starts & bit) == 0) return nullptr;
        return &slab.blocks[line.before + static_cast<u32>(std::popcount(line.starts & (bit - 1)))];
    }
    [[nodiscard]] const Block* find(u64 address) const noexcept {
        return const_cast<HeapSlabs*>(this)->find(address);
    }

    /// fn(address, block) for the blocks of slab @p i, by address.
    template <typename Fn>
    void for_each_block(usize i, Fn&& fn) const {
        const Slab& slab = m_slabs[i];
        usize number = 0;
        for (usize l = 0; l < slab.lines.size(); ++l) {
            for (u64 starts = slab.lines[l].starts; starts != 0; starts &= starts - 1) {
                const u64 address = slab.base + (l * 64 + static_cast<u64>(std::countr_zero(starts))) * kUnit;
                fn(address, slab.blocks[number++]);
            }
        }
    }

private:
    /// The slabs by address; m_slabs has them in the order they were made.
    struct Place {
        u64 base;
        u32 slab;
    };
    std::vector<Slab> m_slabs;
    std::vector<Place> m_places;
};

}  // namespace vitreo::winapi::ntdll
