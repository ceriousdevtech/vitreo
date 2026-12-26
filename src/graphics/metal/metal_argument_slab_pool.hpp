// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file metal_argument_slab_pool.hpp
/// @brief Published descriptor-table words as aligned slices of shared slabs.
///
/// Every published version of a descriptor table (a dirty immediate table,
/// a spliced relocated table) needs GPU-readable words of its own that no
/// later version overwrites while a command buffer may still read them. A
/// separate MTLBuffer per version made every publish a Metal allocation or
/// a pool walk per table. Slices instead bump-allocate out of large shared
/// buffers; a draw binds `buffer` at `offset`.
///
/// Protection. A slab carries the highest recording generation any of its
/// slices was published (or re-published) for, and is reset only once the
/// queue reports that generation complete. A holder that will hand its
/// slice out again in a later generation without republishing (a clean
/// table) keeps the slab's `MetalArgumentSlab` alive through the
/// `shared_ptr`; a slab with an outside owner is never reset, so the
/// re-tag that follows always lands before the slice can be reused.

#include <vitreo/common.hpp>

#include <atomic>
#include <array>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace vitreo::graphics {

/// One shared argument buffer. Owned by MetalArgumentSlabPool; a holder's
/// shared_ptr pins it against reset.
struct MetalArgumentSlab {
    MetalArgumentSlab() = default;
    MetalArgumentSlab(const MetalArgumentSlab&) = delete;
    MetalArgumentSlab& operator=(const MetalArgumentSlab&) = delete;
    ~MetalArgumentSlab();

    /// Retained id<MTLBuffer>, shared storage.
    void* buffer{nullptr};
    u8* contents{nullptr};
    usize capacity{0};
    /// Bytes handed out; only the pool (under its mutex) moves it.
    usize used{0};
    /// Highest generation a slice was tagged with (retag raises it).
    std::atomic<u64> tag{0};

    /// A slice of this slab is read by generation @p generation too.
    void retag(u64 generation) noexcept {
        u64 seen = tag.load(std::memory_order_relaxed);
        while (seen < generation &&
               !tag.compare_exchange_weak(seen, generation,
                                          std::memory_order_acq_rel)) {
        }
    }
};

struct MetalArgumentSlice {
    /// Pins the slab while held (see the file comment).
    std::shared_ptr<MetalArgumentSlab> slab;
    usize offset{0};
    [[nodiscard]] void* buffer() const noexcept {
        return slab ? slab->buffer : nullptr;
    }
    [[nodiscard]] u8* data() const noexcept {
        return slab ? slab->contents + offset : nullptr;
    }
    [[nodiscard]] explicit operator bool() const noexcept {
        return slab != nullptr;
    }
};

class MetalArgumentSlabPool {
public:
    /// Slab size for ordinary tables. A table whose aligned size exceeds it
    /// gets slabs of exactly its own size, pooled by that size.
    static constexpr usize kSlabBytes = 256 * 1024;

    /// The process pool every publish uses. Tests construct their own.
    [[nodiscard]] static MetalArgumentSlabPool& instance();

    /// @p bytes (a multiple of 8) of @p device shared memory at an offset
    /// every Metal buffer binding accepts, tagged @p tag. Reuses a slab only
    /// when no work up to @p completed reads it and no holder pins it. An
    /// empty slice when Metal has no memory or @p bytes cannot be bound.
    [[nodiscard]] MetalArgumentSlice acquire(void* device, usize bytes, u64 tag,
                                             u64 completed);

private:
    struct Pool {
        usize slab_bytes{0};
        /// Slab being appended to.
        std::shared_ptr<MetalArgumentSlab> current;
        /// Filled slabs, oldest first.
        std::deque<std::shared_ptr<MetalArgumentSlab>> full;
    };
    struct DevicePools {
        usize alignment{0};
        usize max_length{0};
        Pool ordinary;
        std::unordered_map<usize, Pool> large;
    };
    [[nodiscard]] static std::shared_ptr<MetalArgumentSlab> reusable(
        Pool& pool, u64 completed);
    [[nodiscard]] static std::shared_ptr<MetalArgumentSlab> allocate(
        void* device, usize capacity);

    /// The pools are sharded by recording thread: parallel D3D12 replay
    /// records tables on several threads at once, and one mutex per table
    /// publish serialized them. A thread keeps its shard; a shard's slabs
    /// are reused only by the threads on it.
    struct Shard {
        std::mutex mu;
        std::unordered_map<void*, DevicePools> devices;
    };
    static constexpr usize kShards = 8;
    std::array<Shard, kShards> m_shards;
};

}  // namespace vitreo::graphics
