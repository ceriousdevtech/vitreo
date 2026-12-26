// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d11_registry_map.hpp
/// @brief RegistryMap: the reader/writer scheme of the D3D11 manager's device
///        and context registries.
///
/// m_devices, m_interfaces, m_context_states, m_active_context_state and
/// m_deferred_annotations are looked up by every guest entry on every
/// thread, and written only when a device, a context or a facet is created
/// or destroyed. Each is a std::unordered_map behind a ReadMostlyLock:
///
///  - find / contains / at / count / size run under a shared hold that
///    covers the lookup only. What they return is a pointer to the
///    element: std::unordered_map never moves an element (a rehash
///    invalidates iterators, not references), so the pointer stays valid
///    until that element is erased. An element is erased only when its
///    object is destroyed, which no legal caller can race (it holds a
///    reference, C14).
///  - emplace / try_emplace / erase run under the exclusive hold.
///  - operator[] is a find, then an insert under the exclusive hold if the
///    key was missing.
///  - There is no ++ on an iterator: a walk is snapshot(), the element
///    pointers taken under one shared hold.
///
/// Never held across a guest call, a backend call or another lock: every
/// hold ends inside the member function that took it (a leaf lock).
///
/// find() first asks a small per-thread memo of the elements this thread
/// found last, valid while the map's erase epoch is unchanged. Every erase
/// takes a new epoch from a process-wide counter before it removes
/// anything, so a memo entry names a live element exactly when a locked
/// find would return the same pointer -- and a map destroyed and rebuilt at
/// the same address never matches the old one's entries. A D3D11 call looks
/// up its device, interface and context several times; the shared hold (two
/// out-of-line calls, a thread-local slot and two sequentially consistent
/// atomics each) was ~5% of the recording thread.
#pragma once

#include <vitreo/common.hpp>

#include "winapi/graphics/common/graphics_locks.hpp"

#include <array>
#include <atomic>
#include <functional>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline d3d11 {

namespace registry_map_detail {
/// The process-wide epoch source (0 is never handed out).
inline std::atomic<u64>& epoch_source() noexcept {
    static std::atomic<u64> source{0};
    return source;
}
[[nodiscard]] inline u64 next_epoch() noexcept {
    return epoch_source().fetch_add(1, std::memory_order_relaxed) + 1;
}
}  // namespace registry_map_detail

template <typename K, typename V, typename Hash = std::hash<K>>
class RegistryMap {
    using Map = std::unordered_map<K, V, Hash>;
    using Lock = graphics_locks::ReadMostlyLock;

public:
    using key_type = K;
    using mapped_type = V;
    using value_type = typename Map::value_type;

    template <typename T>
    class basic_iterator {
    public:
        basic_iterator() noexcept = default;
        explicit basic_iterator(T* p) noexcept : m_p(p) {}
        template <typename U>
        basic_iterator(const basic_iterator<U>& other) noexcept
            : m_p(other.get()) {}
        T& operator*() const noexcept { return *m_p; }
        T* operator->() const noexcept { return m_p; }
        [[nodiscard]] T* get() const noexcept { return m_p; }
        friend bool operator==(const basic_iterator& a,
                               const basic_iterator& b) noexcept {
            return a.m_p == b.m_p;
        }
        friend bool operator!=(const basic_iterator& a,
                               const basic_iterator& b) noexcept {
            return a.m_p != b.m_p;
        }

    private:
        T* m_p{nullptr};
    };
    using iterator = basic_iterator<value_type>;
    using const_iterator = basic_iterator<const value_type>;

    RegistryMap() = default;
    RegistryMap(const RegistryMap&) = delete;
    RegistryMap& operator=(const RegistryMap&) = delete;

    [[nodiscard]] iterator find(const K& key) noexcept {
        return iterator(find_element(key));
    }
    [[nodiscard]] const_iterator find(const K& key) const noexcept {
        return const_iterator(find_element(key));
    }
    [[nodiscard]] iterator end() noexcept { return iterator(); }
    [[nodiscard]] const_iterator end() const noexcept {
        return const_iterator();
    }
    [[nodiscard]] bool contains(const K& key) const noexcept {
        Lock::Shared hold(m_lock);
        return m_map.contains(key);
    }
    [[nodiscard]] usize count(const K& key) const noexcept {
        Lock::Shared hold(m_lock);
        return m_map.count(key);
    }
    [[nodiscard]] usize size() const noexcept {
        Lock::Shared hold(m_lock);
        return m_map.size();
    }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }
    [[nodiscard]] V& at(const K& key) {
        Lock::Shared hold(m_lock);
        return m_map.at(key);
    }
    [[nodiscard]] const V& at(const K& key) const {
        Lock::Shared hold(m_lock);
        return m_map.at(key);
    }
    V& operator[](const K& key) {
        {
            Lock::Shared hold(m_lock);
            const auto it = m_map.find(key);
            if (it != m_map.end()) return it->second;
        }
        Lock::Exclusive hold(m_lock);
        return m_map[key];
    }

    template <typename... Args>
    std::pair<iterator, bool> emplace(Args&&... args) {
        Lock::Exclusive hold(m_lock);
        auto [it, inserted] = m_map.emplace(std::forward<Args>(args)...);
        return {iterator(&*it), inserted};
    }
    template <typename... Args>
    std::pair<iterator, bool> try_emplace(const K& key, Args&&... args) {
        Lock::Exclusive hold(m_lock);
        auto [it, inserted] =
            m_map.try_emplace(key, std::forward<Args>(args)...);
        return {iterator(&*it), inserted};
    }
    template <typename M>
    std::pair<iterator, bool> insert_or_assign(const K& key, M&& value) {
        Lock::Exclusive hold(m_lock);
        auto [it, inserted] =
            m_map.insert_or_assign(key, std::forward<M>(value));
        return {iterator(&*it), inserted};
    }
    usize erase(const K& key) {
        Lock::Exclusive hold(m_lock);
        new_epoch();
        return m_map.erase(key);
    }
    /// Erases the element @p it names; returns end() (there is no "next").
    iterator erase(iterator it) {
        if (it == end()) return end();
        const K key = it->first;
        Lock::Exclusive hold(m_lock);
        new_epoch();
        m_map.erase(key);
        return end();
    }
    /// Moves the element under @p key out and erases it, in one exclusive
    /// hold; nullopt if there was none.
    [[nodiscard]] std::optional<V> take(const K& key) {
        Lock::Exclusive hold(m_lock);
        const auto it = m_map.find(key);
        if (it == m_map.end()) return std::nullopt;
        std::optional<V> out(std::move(it->second));
        new_epoch();
        m_map.erase(it);
        return out;
    }
    void clear() {
        Lock::Exclusive hold(m_lock);
        new_epoch();
        m_map.clear();
    }

    /// Every element, taken under one shared hold; iterating it yields
    /// value_type& as a range-for over the map would. Elements erased
    /// afterwards must not be used.
    template <typename T>
    class Snapshot {
    public:
        class iterator {
        public:
            explicit iterator(T* const* p) noexcept : m_p(p) {}
            T& operator*() const noexcept { return **m_p; }
            iterator& operator++() noexcept {
                ++m_p;
                return *this;
            }
            bool operator!=(const iterator& o) const noexcept {
                return m_p != o.m_p;
            }

        private:
            T* const* m_p;
        };
        explicit Snapshot(std::vector<T*> items) : m_items(std::move(items)) {}
        [[nodiscard]] iterator begin() const noexcept {
            return iterator(m_items.data());
        }
        [[nodiscard]] iterator end() const noexcept {
            return iterator(m_items.data() + m_items.size());
        }
        [[nodiscard]] usize size() const noexcept { return m_items.size(); }

    private:
        std::vector<T*> m_items;
    };
    [[nodiscard]] Snapshot<value_type> snapshot() {
        Lock::Shared hold(m_lock);
        std::vector<value_type*> out;
        out.reserve(m_map.size());
        for (auto& entry : m_map) out.push_back(&entry);
        return Snapshot<value_type>(std::move(out));
    }
    [[nodiscard]] Snapshot<const value_type> snapshot() const {
        Lock::Shared hold(m_lock);
        std::vector<const value_type*> out;
        out.reserve(m_map.size());
        for (const auto& entry : m_map) out.push_back(&entry);
        return Snapshot<const value_type>(std::move(out));
    }
    /// Calls @p f(key, value) for every element while holding the shared
    /// hold: @p f must not touch this map or take another lock.
    template <typename F>
    void for_each(F&& f) const {
        Lock::Shared hold(m_lock);
        for (const auto& [key, value] : m_map) f(key, value);
    }

private:
    /// One remembered find of this thread.
    struct MemoEntry {
        const RegistryMap* map{nullptr};
        u64 epoch{0};
        K key{};
        value_type* element{nullptr};
    };
    static constexpr usize kMemoEntries = 8;

    [[nodiscard]] MemoEntry& memo_entry(const K& key) const noexcept {
        // Shared by every map of this instantiation on this thread; the
        // entry names its map.
        static thread_local std::array<MemoEntry, kMemoEntries> memo{};
        const u64 mixed =
            (static_cast<u64>(Hash{}(key)) ^
             static_cast<u64>(reinterpret_cast<std::uintptr_t>(this))) *
            0x9E3779B97F4A7C15ull;
        return memo[static_cast<usize>(mixed >> 61)];
    }

    [[nodiscard]] value_type* find_element(const K& key) const noexcept {
        MemoEntry& memo = memo_entry(key);
        // Read before the lookup: an erase after this load leaves the entry
        // stamped with the older epoch, so it is not trusted again.
        const u64 epoch = m_epoch.load(std::memory_order_acquire);
        if (memo.map == this && memo.epoch == epoch && memo.key == key) {
            return memo.element;
        }
        Lock::Shared hold(m_lock);
        const auto it = m_map.find(key);
        if (it == m_map.end()) return nullptr;
        value_type* const element = const_cast<value_type*>(&*it);
        memo = MemoEntry{this, epoch, key, element};
        return element;
    }

    /// Under the exclusive hold, before anything is erased.
    void new_epoch() noexcept {
        m_epoch.store(registry_map_detail::next_epoch(),
                      std::memory_order_release);
    }

    mutable Lock m_lock;
    Map m_map;
    /// Changes before every erase (see the file comment).
    std::atomic<u64> m_epoch{registry_map_detail::next_epoch()};
};

}  // namespace vitreo::winapi::d3d11
