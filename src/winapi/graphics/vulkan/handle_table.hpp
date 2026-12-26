// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file handle_table.hpp
/// @brief Handle-to-object table that several threads may add to at once.
///
/// Vulkan lets every recording thread allocate descriptor sets from its own
/// pool at the same time, once per draw in some engines. Taking the manager's
/// lock exclusively for each of those stops every other recording thread, so
/// find() and emplace() here need that lock only shared: a shard's own lock
/// guards its map for the few instructions they take. Entries never move, so a
/// found entry stays valid until it is removed.
///
/// extract() and erase() need no other thread to be using that entry. Vulkan
/// promises it for the sets of a pool being reset or freed (the pool and its
/// sets are externally synchronized), and the manager's lock, held shared,
/// keeps the queue threads out. erase_if() needs that lock exclusively.

#include "core/sync/spin_rwlock.hpp"

#include <vitreo/common.hpp>

#include <array>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline vulkan {

template <typename State>
class SharedHandleTable {
    using Map = std::unordered_map<u64, State>;

public:
    using value_type = typename Map::value_type;
    using node_type = typename Map::node_type;

    template <typename Value>
    class Found {
    public:
        explicit Found(Value* entry = nullptr) : m_entry(entry) {}
        Value* operator->() const { return m_entry; }
        Value& operator*() const { return *m_entry; }
        bool operator==(const Found&) const = default;

    private:
        Value* m_entry;
    };
    using iterator = Found<value_type>;
    using const_iterator = Found<const value_type>;

    [[nodiscard]] iterator find(u64 handle) {
        auto& shard = shard_of(handle);
        std::lock_guard lock(shard.lock);
        const auto entry = shard.map.find(handle);
        return iterator(entry == shard.map.end() ? nullptr : &*entry);
    }
    [[nodiscard]] const_iterator find(u64 handle) const {
        const auto entry = const_cast<SharedHandleTable*>(this)->find(handle);
        return const_iterator(entry == iterator() ? nullptr : &*entry);
    }
    [[nodiscard]] iterator end() { return iterator(); }
    [[nodiscard]] const_iterator end() const { return const_iterator(); }

    void emplace(u64 handle, State&& state) {
        auto& shard = shard_of(handle);
        std::lock_guard lock(shard.lock);
        shard.map.emplace(handle, std::move(state));
    }

    /// Files an extracted entry again, under a new handle.
    void insert(u64 handle, node_type&& entry) {
        entry.key() = handle;
        auto& shard = shard_of(handle);
        std::lock_guard lock(shard.lock);
        shard.map.insert(std::move(entry));
    }

    [[nodiscard]] node_type extract(iterator entry) {
        auto& shard = shard_of(entry->first);
        std::lock_guard lock(shard.lock);
        return shard.map.extract(entry->first);
    }
    void erase(iterator entry) { (void)extract(entry); }

    template <typename Predicate>
    void erase_if(Predicate predicate) {
        for (auto& shard : m_shards) {
            std::lock_guard lock(shard.lock);
            std::erase_if(shard.map, predicate);
        }
    }

    /// Moves every entry into @p target. No entry changes its address. Needs
    /// the manager's lock exclusively.
    void drain_into(Map& target) {
        for (auto& shard : m_shards) target.merge(shard.map);
    }

private:
    struct alignas(128) Shard {
        SpinRwLock lock;
        Map map;
    };
    // Handles are consecutive numbers, so threads that allocate together land
    // in different shards.
    [[nodiscard]] Shard& shard_of(u64 handle) { return m_shards[handle % m_shards.size()]; }
    std::array<Shard, 64> m_shards;
};

/// A table of objects that are looked up far more often than they come and go:
/// buffers, images and their views, several of which every descriptor write
/// names, while a streaming engine creates and destroys them all the time.
///
/// add() and bury() need the manager's lock only shared. What they change is
/// kept aside, and the next holder of the exclusive lock settles it into a
/// plain map: a lookup there writes nothing, so ten recording threads naming
/// one image do not pass a cache line around. A buried entry stays findable
/// until then. Entries never move. The other members need the lock exclusively.
template <typename State>
class LayeredHandleTable {
    using Map = std::unordered_map<u64, State>;
    using Added = SharedHandleTable<State>;

public:
    using node_type = typename Map::node_type;
    using iterator = typename Added::iterator;
    using const_iterator = typename Added::const_iterator;

    [[nodiscard]] iterator find(u64 handle) {
        if (const auto entry = m_settled.find(handle); entry != m_settled.end()) return iterator(&*entry);
        if (m_added_count.load(std::memory_order_acquire) == 0) return iterator();
        return m_added.find(handle);
    }
    [[nodiscard]] const_iterator find(u64 handle) const {
        const auto entry = const_cast<LayeredHandleTable*>(this)->find(handle);
        return const_iterator(entry == iterator() ? nullptr : &*entry);
    }
    [[nodiscard]] iterator end() { return iterator(); }
    [[nodiscard]] const_iterator end() const { return const_iterator(); }
    /// @p handle must be in the table.
    [[nodiscard]] State& at(u64 handle) { return find(handle)->second; }
    [[nodiscard]] const State& at(u64 handle) const { return find(handle)->second; }

    /// With the manager's lock held shared.
    void add(u64 handle, State&& state) {
        m_added.emplace(handle, std::move(state));
        m_added_count.fetch_add(1, std::memory_order_release);
    }
    /// With the manager's lock held shared: the application destroyed
    /// @p handle, and take_buried() names it to the next exclusive holder.
    void bury(u64 handle) {
        std::lock_guard lock(m_buried_lock);
        m_buried.push_back(handle);
    }

    /// Whether anything was added or buried since. With the manager's lock
    /// held exclusively, or the part of it that add() and bury() share.
    [[nodiscard]] bool unsettled() const {
        return m_added_count.load(std::memory_order_relaxed) != 0 || !m_buried.empty();
    }
    /// Files what add() kept aside.
    void settle() {
        if (m_added_count.exchange(0, std::memory_order_relaxed)) m_added.drain_into(m_settled);
    }
    [[nodiscard]] std::vector<u64> take_buried() { return std::exchange(m_buried, {}); }
    void emplace(u64 handle, State&& state) { m_settled.emplace(handle, std::move(state)); }
    /// Empty when @p handle is not in the table.
    [[nodiscard]] node_type extract(u64 handle) {
        settle();
        return m_settled.extract(handle);
    }
    void erase(u64 handle) { (void)extract(handle); }
    template <typename Predicate>
    void erase_if(Predicate predicate) {
        settle();
        std::erase_if(m_settled, predicate);
    }
    [[nodiscard]] usize size() {
        settle();
        return m_settled.size();
    }

private:
    Map m_settled;
    Added m_added;
    std::atomic<u32> m_added_count{0};
    SpinRwLock m_buried_lock;
    std::vector<u64> m_buried;
};

} // namespace vitreo::winapi::vulkan
