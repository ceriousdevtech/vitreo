// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file translation_store_index.hpp
/// @brief Lookup tables over the translation store's records, and the one
///        copy of them that every process of a capsule maps.
///
/// A store of 1.5 million records needed 160 MB of tables, and each process
/// of a multi-process guest built its own: 3.8 GB across 24 processes, and
/// none of them ready within the first compile's wait. The tables are now
/// packed (8 bytes a record slot, 16 a shape slot) and kept in a file
/// (`index.tsx`) that is mapped read-only, so the host holds one evictable
/// copy. A process builds private tables only for records newer than it.
///
/// Like the segment sidecars this is a hint: whatever a slot names is checked
/// in full (bounds, header, key, guest bytes, MAC) before it is used, so a
/// damaged file costs misses, never a wrong translation.

#pragma once

#include <vitreo/types.hpp>

#include <array>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace vitreo::cpu::jit::tstore {

/// One record as the tables need it. `segment` numbers a caller-side list.
struct IndexRecord {
    u64 tag;
    u64 start_addr;
    u32 offset;  ///< record start within its segment, 8-byte aligned
    u32 segment;
    u32 guest_size;
    u32 shape;  ///< 0: not served by address
};
static_assert(sizeof(IndexRecord) == 32);

/// One distinct (address, guest size, shape word); `shape == 0` is empty.
struct IndexShape {
    u64 addr{0};
    u32 guest_size{0};
    u32 shape{0};
};
static_assert(sizeof(IndexShape) == 16);

/// The most segments one set of tables can number (12 bits, 0 reserved).
inline constexpr u32 kIndexMaxSegments = 4094;

/// Open-addressed tables, in this process's heap or in the mapped file.
/// Every probe is bounded by the table size: the file is not trusted.
struct IndexView {
    std::span<const u64> slots;          ///< size 0 or a power of two
    std::span<const IndexShape> shapes;  ///< likewise

    static constexpr u64 kOffsetBits = 29;
    static constexpr u64 kSegmentBits = 12;
    static constexpr u64 kTagShift = kOffsetBits + kSegmentBits;

    static constexpr u64 pack(u64 tag, u32 segment, u32 offset) noexcept {
        return (tag >> kTagShift << kTagShift) | (u64{segment} + 1) << kOffsetBits |
               (offset >> 3);
    }
    static constexpr usize shape_home(u64 addr) noexcept {
        return static_cast<usize>((addr * 0x9E3779B97F4A7C15ull) >> 20);
    }

    /// f(segment, offset) for each record that may carry @p tag, until it
    /// returns true.
    template <typename F>
    bool for_tag(u64 tag, F&& f) const {
        if (slots.empty()) return false;
        const usize mask = slots.size() - 1;
        for (usize n = 0, i = static_cast<usize>(tag) & mask; n <= mask; ++n, i = (i + 1) & mask) {
            const u64 slot = slots[i];
            if (slot == 0) return false;
            if ((slot ^ tag) >> kTagShift != 0) continue;
            const u32 segment = static_cast<u32>(slot >> kOffsetBits) & ((1u << kSegmentBits) - 1);
            if (segment == 0) continue;
            if (f(segment - 1, static_cast<u32>(slot & ((1u << kOffsetBits) - 1)) << 3)) return true;
        }
        return false;
    }

    /// f(shape) for each shape of @p addr, until it returns true.
    template <typename F>
    bool for_shapes_at(u64 addr, F&& f) const {
        if (shapes.empty()) return false;
        const usize mask = shapes.size() - 1;
        for (usize n = 0, i = shape_home(addr) & mask; n <= mask; ++n, i = (i + 1) & mask) {
            const IndexShape& s = shapes[i];
            if (s.shape == 0) return false;
            if (s.addr == addr && f(s)) return true;
        }
        return false;
    }
};

/// Tables in this process's heap.
class IndexTables {
public:
    IndexTables() = default;
    explicit IndexTables(std::span<const IndexRecord> records);
    [[nodiscard]] IndexView view() const noexcept { return {m_slots, m_shapes}; }

private:
    std::vector<u64> m_slots;
    std::vector<IndexShape> m_shapes;
};

/// A segment the shared tables cover: its first `bytes` bytes, which hold
/// `records` records.
struct IndexSegment {
    u64 mac;  ///< SegmentHeader::mac, the segment's identity
    u32 bytes;
    u32 records;
};
static_assert(sizeof(IndexSegment) == 16);

/// The mapped `index.tsx` of a store directory.
class SharedIndexFile {
public:
    /// Nothing when the file is absent, of another @p version, or not the
    /// size its header describes.
    static std::optional<SharedIndexFile> open(const std::string& path, u32 version);
    /// Write tables over @p records and move them into place, so a reader
    /// sees the old file or the whole new one. @p tmp_path is locked while it
    /// is written: an abandoned one can be told by its free lock.
    static bool write(const std::string& path, const std::string& tmp_path, u32 version,
                      std::span<const IndexSegment> segments,
                      std::span<const IndexRecord> records);

    SharedIndexFile(SharedIndexFile&& o) noexcept;
    SharedIndexFile& operator=(SharedIndexFile&& o) noexcept;
    ~SharedIndexFile();

    [[nodiscard]] std::span<const IndexSegment> segments() const noexcept { return m_segments; }
    [[nodiscard]] IndexView view() const noexcept { return m_view; }
    /// Differs between two files written to the same path.
    [[nodiscard]] u64 identity() const noexcept { return m_identity; }

private:
    SharedIndexFile() = default;
    void* m_map{nullptr};
    usize m_size{0};
    u64 m_identity{0};
    std::span<const IndexSegment> m_segments;
    IndexView m_view;
};

}  // namespace vitreo::cpu::jit::tstore
