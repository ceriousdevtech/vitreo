// SPDX-License-Identifier: LGPL-2.1-only
/// @file parted_map.hpp
/// @brief A hash map that never relinks all of its entries at once.

#pragma once

#include <vitreo/common.hpp>

#include <array>
#include <cassert>
#include <memory>
#include <type_traits>
#include <utility>

namespace vitreo {

/// A hash map in 64 parts, for tables that grow to hundreds of thousands of
/// entries while the program runs, as the translator's do. A single table
/// relinks all of its entries when it grows: tens of milliseconds in one go,
/// with every other thread waiting if they share it. A part relinks 1/64 of
/// them. The caller does the locking.
///
/// The entries lie in the table itself (open addressing, linear probe): the
/// table of a large program is cold at every use, and an entry costs one
/// cache miss where a node behind a bucket costs three, one after the other.
/// prefetch() takes that one ahead of time. So a reference into the map lasts
/// only until the next entry is added or erased.
///
/// Keys are integers or pointers. All bits set is no key: nothing is ever
/// found under it and it must not be added.
template <typename K, typename V>
class PartedMap {
    static_assert(sizeof(K) <= sizeof(u64));
    static_assert(std::is_nothrow_move_assignable_v<V>);

public:
    [[nodiscard]] static constexpr bool is_key(const K& key) noexcept {
        return key != no_key();
    }
    [[nodiscard]] V* find(const K& key) noexcept {
        const u64 h = hash(key);
        Part& part = m_parts[h >> kPartShift];
        const u32 at = part.find(key, h);
        return at == kNowhere ? nullptr : &part.slots[at].value;
    }
    [[nodiscard]] const V* find(const K& key) const noexcept {
        return const_cast<PartedMap*>(this)->find(key);
    }
    /// Fetch what a find() or operator[] of @p key is going to read.
    void prefetch(const K& key) const noexcept {
        const u64 h = hash(key);
        const Part& part = m_parts[h >> kPartShift];
        if (part.room != 0) __builtin_prefetch(&part.slots[part.home(h)], 1);
    }
    [[nodiscard]] V& operator[](const K& key) {
        assert(is_key(key));
        const u64 h = hash(key);
        Part& part = m_parts[h >> kPartShift];
        if (const u32 at = part.find(key, h); at != kNowhere) return part.slots[at].value;
        if (!part.has_room_for_one()) part.resize(part.room + part.room / 2 + 4);
        Slot& slot = part.slots[part.free_slot(h)];
        slot.key = key;
        ++part.size;
        ++m_size;
        return slot.value;
    }
    void erase(const K& key) {
        const u64 h = hash(key);
        Part& part = m_parts[h >> kPartShift];
        const u32 at = part.find(key, h);
        if (at == kNowhere) return;
        part.erase_at(at);
        --m_size;
    }
    void clear() {
        for (Part& part : m_parts) part = Part{};
        m_size = 0;
    }
    [[nodiscard]] usize size() const noexcept { return m_size; }
    [[nodiscard]] bool empty() const noexcept { return m_size == 0; }
    /// @p f gets (key, value) of every entry; it must not add or erase.
    template <typename F>
    void for_each(F&& f) {
        for (Part& part : m_parts) {
            for (u32 i = 0; i < part.room; ++i) {
                Slot& slot = part.slots[i];
                if (is_key(slot.key)) f(std::as_const(slot.key), slot.value);
            }
        }
    }
    /// Drop every entry @p dead(key, value) answers yes for. It may be asked
    /// about an entry that stays more than once.
    template <typename F>
    void erase_if(F&& dead) {
        for (Part& part : m_parts) erase_from(part, dead);
    }
    static constexpr usize kParts = 64;
    /// Part @p i (< kParts) only: drop the entries @p dead answers yes for,
    /// and the table's room for as many again. For a caller that gives
    /// memory back and lets go of its lock between two parts.
    template <typename F>
    void trim_part(usize i, F&& dead) {
        Part& part = m_parts[i];
        erase_from(part, dead);
        if (part.size == 0) {
            part = Part{};
        } else if (part.room > 2 * part.size + 8) {
            part.resize(part.size + part.size / 2 + 4);
        }
    }
    /// Look at the next @p slots places in the table, wherever the last call
    /// stopped, and drop the entries @p dead answers yes for. It gets the
    /// value, or the key and the value.
    template <typename F>
    void sweep_some(usize slots, F&& dead) {
        for (; slots != 0; --slots) {
            Part& part = m_parts[m_sweep_part];
            if (m_sweep_at >= part.room) {
                m_sweep_at = 0;
                m_sweep_part = (m_sweep_part + 1) % kParts;
                continue;
            }
            Slot& slot = part.slots[m_sweep_at];
            if (is_key(slot.key) && answer(dead, slot)) {
                part.erase_at(m_sweep_at);  // another may have taken the place
                --m_size;
            } else {
                ++m_sweep_at;
            }
        }
    }

private:
    [[nodiscard]] static constexpr K no_key() noexcept {
        if constexpr (std::is_pointer_v<K>) {
            return reinterpret_cast<K>(~uintptr_t{0});
        } else {
            return static_cast<K>(~u64{0});
        }
    }
    static constexpr int kPartShift = 58;
    static constexpr u32 kNowhere = ~u32{0};
    [[nodiscard]] static u64 hash(const K& key) noexcept {
        u64 bits = 0;
        if constexpr (std::is_pointer_v<K>) {
            bits = reinterpret_cast<uintptr_t>(key);
        } else {
            bits = static_cast<u64>(key);
        }
        bits *= 0x9E3779B97F4A7C15ull;
        return (bits ^ (bits >> 32)) * 0xBF58476D1CE4E5B9ull;
    }

    struct Slot {
        K key{no_key()};
        V value{};
    };
    /// At most four fifths full, and it grows by half: a program's threads
    /// hold millions of entries between them.
    struct Part {
        std::unique_ptr<Slot[]> slots;
        u32 room{0};
        u32 size{0};

        [[nodiscard]] bool has_room_for_one() const noexcept {
            return (u64{size} + 1) * 5 <= u64{room} * 4;
        }
        /// The bits below the ones that chose the part, scaled to the room.
        [[nodiscard]] u32 home(u64 h) const noexcept {
            return static_cast<u32>((((h << 6) >> 32) * room) >> 32);
        }
        [[nodiscard]] u32 next(u32 i) const noexcept { return i + 1 == room ? 0 : i + 1; }
        [[nodiscard]] u32 find(const K& key, u64 h) const noexcept {
            if (size == 0 || !is_key(key)) return kNowhere;
            for (u32 i = home(h);; i = next(i)) {
                if (slots[i].key == key) return i;
                if (!is_key(slots[i].key)) return kNowhere;
            }
        }
        [[nodiscard]] u32 free_slot(u64 h) const noexcept {
            u32 i = home(h);
            while (is_key(slots[i].key)) i = next(i);
            return i;
        }
        void resize(u32 to) {
            Part grown{std::make_unique<Slot[]>(to), to, size};
            for (u32 i = 0; i < room; ++i) {
                if (!is_key(slots[i].key)) continue;
                grown.slots[grown.free_slot(hash(slots[i].key))] = std::move(slots[i]);
            }
            *this = std::move(grown);
        }
        /// No marker stays behind: the entries that had been pushed past the
        /// place move up to it.
        void erase_at(u32 hole) noexcept {
            for (u32 i = next(hole); is_key(slots[i].key); i = next(i)) {
                const u32 at = home(hash(slots[i].key));
                const bool stays = hole < i ? (at > hole && at <= i) : (at > hole || at <= i);
                if (stays) continue;
                slots[hole] = std::move(slots[i]);
                hole = i;
            }
            slots[hole] = Slot{};
            --size;
        }
    };

    template <typename F>
    [[nodiscard]] static bool answer(F& dead, Slot& slot) {
        if constexpr (std::is_invocable_v<F&, const K&, V&>) {
            return dead(std::as_const(slot.key), slot.value);
        } else {
            return dead(slot.value);
        }
    }
    template <typename F>
    void erase_from(Part& part, F& dead) {
        for (u32 i = 0; i < part.room;) {
            if (is_key(part.slots[i].key) && answer(dead, part.slots[i])) {
                part.erase_at(i);  // another may have taken the place
                --m_size;
            } else {
                ++i;
            }
        }
    }

    std::array<Part, kParts> m_parts{};
    usize m_size{0};
    usize m_sweep_part{0};
    u32 m_sweep_at{0};
};

}  // namespace vitreo
