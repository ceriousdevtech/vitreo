// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file stable_handle_table.hpp
/// @brief Handle-to-object table whose lookups take no lock and whose objects
/// never move.
///
/// Descriptor sets, their pools and their layouts, and what their descriptors
/// name, are looked up several times per recorded draw, by every recording
/// thread at once. Here the handle says where the object is: its low bits are
/// the object's place, the bits above count how often that place was given out.
/// A lookup is two loads, and writes nothing.
///
/// A place belongs to the table until the table dies, so a stale handle finds
/// memory that is still an object, sees that the object now has another handle
/// (or none), and is refused. That holds even while another thread closes or
/// reopens the place.
///
/// What the object holds is not guarded: one thread at a time may change it, as
/// Vulkan's external synchronization requires of the application (spec
/// "Threading Behavior").

#include <vitreo/common.hpp>

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

namespace vitreo::winapi::inline vulkan {

/// Base of an object in a StableHandleTable. The handle belongs to the place:
/// assigning an object replaces what it holds, never its handle.
class StableHandle {
public:
    StableHandle() = default;
    StableHandle(const StableHandle&) noexcept {}
    StableHandle& operator=(const StableHandle&) noexcept { return *this; }
    ~StableHandle() = default;

    /// The object's handle; 0 while it has none.
    [[nodiscard]] u64 handle() const noexcept { return m_live.load(std::memory_order_acquire); }

private:
    template <typename State, u32 kPlaceBits>
    friend class StableHandleTable;
    std::atomic<u64> m_live{0};
    u32 m_place{0};
    u32 m_serial{0};
};

/// @tparam kPlaceBits how many low bits of a handle are the place.
template <typename State, u32 kPlaceBits = 32>
class StableHandleTable {
public:
    StableHandleTable() = default;
    ~StableHandleTable() {
        for (auto& chunk : m_chunks) delete[] chunk.load(std::memory_order_relaxed);
    }
    StableHandleTable(const StableHandleTable&) = delete;
    StableHandleTable& operator=(const StableHandleTable&) = delete;

    /// The object with @p handle, or null.
    [[nodiscard]] State* find(u64 handle) const noexcept {
        const u32 place = static_cast<u32>(handle & kPlaceMask) - 1;
        if (place >= kPlaces) return nullptr;
        State* const chunk = m_chunks[place / kChunk].load(std::memory_order_acquire);
        if (chunk == nullptr) return nullptr;
        State& state = chunk[place % kChunk];
        return state.handle() == handle && handle != 0 ? &state : nullptr;
    }

    /// A place without a handle, holding what its last owner left in it; null
    /// when the table is full.
    [[nodiscard]] State* take() {
        std::lock_guard lock(m_mutex);
        if (m_free.empty()) {
            if (m_chunks_used == m_chunks.size()) return nullptr;
            auto chunk = std::make_unique<State[]>(kChunk);
            m_free.reserve(kChunk * (usize{m_chunks_used} + 1));
            for (u32 i = kChunk; i-- > 0;) {
                chunk[i].m_place = m_chunks_used * kChunk + i;
                m_free.push_back(&chunk[i]);
            }
            m_chunks[m_chunks_used++].store(chunk.release(), std::memory_order_release);
        }
        State* const state = m_free.back();
        m_free.pop_back();
        return state;
    }
    /// Gives back a place from take() that has no handle.
    void put_back(State* state) {
        std::lock_guard lock(m_mutex);
        m_free.push_back(state);
    }

    /// Gives @p state a handle no object of this table had before.
    static u64 open(State& state) noexcept {
        if (++state.m_serial == 0) state.m_serial = 1;
        const u64 handle = u64{state.m_serial} << kPlaceBits | (state.m_place + 1);
        state.m_live.store(handle, std::memory_order_release);
        return handle;
    }
    /// From here on no lookup finds @p state.
    static void close(State& state) noexcept { state.m_live.store(0, std::memory_order_release); }

    /// Calls @p visit for every object with a handle; it may close the one it
    /// is given. No other thread may open or close one meanwhile.
    template <typename Visit>
    void for_each(Visit visit) {
        for (u32 c = 0; c < m_chunks_used; ++c) {
            State* const chunk = m_chunks[c].load(std::memory_order_acquire);
            for (u32 i = 0; i < kChunk; ++i) {
                if (chunk[i].handle() != 0) visit(chunk[i]);
            }
        }
    }

private:
    static constexpr u32 kChunk = 256;
    /// Four million objects at once: far beyond what fits in memory.
    static constexpr u32 kPlaces = 1u << 22;
    static constexpr u64 kPlaceMask = (u64{1} << kPlaceBits) - 1;
    static_assert(kPlaces <= kPlaceMask && kPlaceBits <= 32);
    std::array<std::atomic<State*>, kPlaces / kChunk> m_chunks{};
    std::mutex m_mutex;  ///< Guards m_free and m_chunks_used.
    std::vector<State*> m_free;
    u32 m_chunks_used{0};
};

} // namespace vitreo::winapi::vulkan
