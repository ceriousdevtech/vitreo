// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

/// @file packed_nodes.hpp
/// @brief Storage and lookup for tables with an entry per translated block.
///
/// A large process has over a million such entries. In a node container each
/// one is a malloc block of its own with its links and a bucket. Here the
/// entries lie side by side in slabs, and 32-bit numbers name them.

#include <vitreo/common.hpp>

#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <utility>
#include <vector>

namespace vitreo::cpu::jit {

/// Bits of a node's number (NodePool); AddressIndex keeps more in the rest.
inline constexpr u32 kNodeNumberBits = 24;

/// Storage for nodes of one type. A node stays where it is until it is given
/// back. Its number is its slab's index above its position + 1; 0 names none.
/// Only storage: the caller constructs and destroys the nodes.
template <typename Node>
class NodePool {
public:
    /// @p owner is what owner_of() answers for every node of the pool.
    explicit NodePool(void* owner = nullptr) noexcept : m_owner(owner) {}
    ~NodePool() { clear(); }
    NodePool(const NodePool&) = delete;
    NodePool& operator=(const NodePool&) = delete;

    /// Storage for one node, or 0: no memory, or kMostNodes are in use.
    [[nodiscard]] u32 take() {
        if (m_spare != 0) return std::exchange(m_spare, 0u);
        if (m_roomy == 0 && !add_slab()) return 0;
        Slab* const slab = m_slabs[m_roomy - 1];
        u32 position = 0;
        if (slab->free_node != 0) {
            position = slab->free_node - 1u;
            std::memcpy(&slab->free_node, node(slab, position), sizeof(u16));
        } else {
            position = slab->unused++;
        }
        if (++slab->live == kNodesPerSlab) leave_roomy(slab);
        return slab->index << kPositionBits | (position + 1);
    }

    /// Takes the storage of a destroyed node back.
    void give_back(u32 number) noexcept {
        if (m_spare == 0) {
            m_spare = number;
            return;
        }
        Slab* const slab = m_slabs[number >> kPositionBits];
        const u32 position = (number & kPositionMask) - 1;
        if (slab->live-- == kNodesPerSlab) enter_roomy(slab);
        if (slab->live == 0 && (slab->previous_roomy != 0 || slab->next_roomy != 0)) {
            // Another slab has room, so this one's memory can go.
            leave_roomy(slab);
            m_slabs[slab->index] = nullptr;
            m_free_indexes.push_back(slab->index);
            std::free(slab);
            return;
        }
        std::memcpy(node(slab, position), &slab->free_node, sizeof(u16));
        slab->free_node = static_cast<u16>(position + 1);
    }

    /// Where to construct the node of a number take() gave.
    [[nodiscard]] void* storage(u32 number) const noexcept {
        return node(m_slabs[number >> kPositionBits], (number & kPositionMask) - 1);
    }
    [[nodiscard]] Node& at(u32 number) const noexcept {
        return *std::launder(static_cast<Node*>(storage(number)));
    }
    [[nodiscard]] static u32 number_of(const Node* of) noexcept {
        Slab* const slab = slab_of(of);
        const usize offset = reinterpret_cast<const u8*>(of) - node(slab, 0);
        return slab->index << kPositionBits | static_cast<u32>(offset / sizeof(Node) + 1);
    }
    [[nodiscard]] static void* owner_of(const Node* of) noexcept { return slab_of(of)->owner; }

    /// Frees every slab. The nodes are destroyed already.
    void clear() noexcept {
        for (Slab* slab : m_slabs) std::free(slab);
        m_slabs.clear();
        m_free_indexes.clear();
        m_roomy = m_spare = 0;
    }

private:
    /// Aligned to its size, so that a node's address leads to its slab.
    static constexpr usize kSlabBytes = 16384;
    struct Slab {
        void* owner;
        u32 index;      ///< in m_slabs
        u16 live;       ///< nodes in use
        u16 unused;     ///< the nodes from here on were never in use
        u16 free_node;  ///< position + 1 of one given back; it holds the next
        u32 previous_roomy, next_roomy;  ///< in the list of slabs with room: index + 1
    };
    static constexpr usize kHeaderBytes = 32;
    static_assert(sizeof(Slab) <= kHeaderBytes && alignof(Node) <= kHeaderBytes);

    static constexpr u32 kPositionBits = 8;
    static constexpr u32 kPositionMask = (1u << kPositionBits) - 1;
    static constexpr usize kMostSlabs = usize{1} << (kNodeNumberBits - kPositionBits);
    static constexpr u32 kNodesPerSlab =
        static_cast<u32>((kSlabBytes - kHeaderBytes) / sizeof(Node));
    static_assert(kNodesPerSlab > 1 && kNodesPerSlab <= kPositionMask);

public:
    static constexpr usize kMostNodes = kMostSlabs * kNodesPerSlab;

private:
    [[nodiscard]] static u8* node(Slab* slab, u32 position) noexcept {
        return reinterpret_cast<u8*>(slab) + kHeaderBytes + position * sizeof(Node);
    }
    [[nodiscard]] static Slab* slab_of(const Node* of) noexcept {
        return reinterpret_cast<Slab*>(reinterpret_cast<uintptr_t>(of) & ~(kSlabBytes - 1));
    }

    [[nodiscard]] bool add_slab() {
        if (m_free_indexes.empty() && m_slabs.size() == kMostSlabs) return false;
        void* raw = nullptr;
        if (::posix_memalign(&raw, kSlabBytes, kSlabBytes) != 0) return false;
        u32 index = 0;
        if (!m_free_indexes.empty()) {
            index = m_free_indexes.back();
            m_free_indexes.pop_back();
        } else {
            index = static_cast<u32>(m_slabs.size());
            m_slabs.push_back(nullptr);
        }
        m_slabs[index] = new (raw) Slab{m_owner, index, 0, 0, 0, 0, 0};
        enter_roomy(m_slabs[index]);
        return true;
    }
    void enter_roomy(Slab* slab) noexcept {
        slab->previous_roomy = 0;
        slab->next_roomy = m_roomy;
        if (m_roomy != 0) m_slabs[m_roomy - 1]->previous_roomy = slab->index + 1;
        m_roomy = slab->index + 1;
    }
    void leave_roomy(Slab* slab) noexcept {
        if (slab->previous_roomy != 0) {
            m_slabs[slab->previous_roomy - 1]->next_roomy = slab->next_roomy;
        } else {
            m_roomy = slab->next_roomy;
        }
        if (slab->next_roomy != 0) {
            m_slabs[slab->next_roomy - 1]->previous_roomy = slab->previous_roomy;
        }
    }

    void* const m_owner;
    std::vector<Slab*> m_slabs;  ///< null: freed, its index can be used again
    std::vector<u32> m_free_indexes;
    u32 m_roomy{0};  ///< a slab with room: index + 1
    /// The last node given back, for the next take(): a full cache removes one
    /// for each it adds.
    u32 m_spare{0};
};

/// Finds a node's number by its guest address, one per address. Open
/// addressing: a slot is a number under its mark, four bits each for how far
/// the slot is from the one the address asks for and for more of the address's
/// hash. A slot with another mark is another address's, so its node, likely
/// not in the CPU's cache, is not looked at; and a removal knows from the mark
/// which entries may move up. @p address_of answers the address of the node
/// with a number.
class AddressIndex {
public:
    [[nodiscard]] usize size() const noexcept { return m_size; }

    /// 0 when there is none.
    template <typename AddressOf>
    [[nodiscard]] u32 find(GuestAddr addr, const AddressOf& address_of) const noexcept {
        const u64 hash = hash_of(addr);
        const u32 tag = tag_of(hash);
        u32 at = home(hash);
        for (u32 distance = 0;; ++distance, at = (at + 1) & m_mask) {
            const u32 slot = m_slots[at];
            if (slot == 0) return 0;
            if (slot >> kNodeNumberBits != mark(distance, tag)) continue;
            if (address_of(slot & kNumberMask) == addr) return slot & kNumberMask;
        }
    }

    /// The index must hold no number for @p addr.
    template <typename AddressOf>
    void add(GuestAddr addr, u32 number, const AddressOf& address_of) {
        if ((m_size + 1) * 4 > m_slot_count * 3) grow(address_of);
        enter(addr, number);
        ++m_size;
    }

    /// Takes out @p number, which the index holds for @p addr.
    template <typename AddressOf>
    void remove(GuestAddr addr, u32 number, const AddressOf& address_of) noexcept {
        u32 hole = slot_of(addr, number);
        // Close the hole with the next of its run that may lie there.
        for (u32 at = (hole + 1) & m_mask; m_own[at] != 0; at = (at + 1) & m_mask) {
            const u32 slot = m_own[at];
            u32 distance = slot >> (kNodeNumberBits + kTagBits);
            if (distance == kFar) {
                distance = (at - home(hash_of(address_of(slot & kNumberMask)))) & m_mask;
            }
            const u32 up = (at - hole) & m_mask;
            if (distance < up) continue;
            const u32 tag = slot >> kNodeNumberBits & kTagMask;
            m_own[hole] = mark(distance - up, tag) << kNodeNumberBits | (slot & kNumberMask);
            hole = at;
        }
        m_own[hole] = 0;
        --m_size;
    }

    /// @p number takes the place of @p old for @p addr.
    void replace(GuestAddr addr, u32 old, u32 number) noexcept {
        u32& slot = m_own[slot_of(addr, old)];
        slot = (slot & ~kNumberMask) | number;
    }

    /// In no particular order. @p fn must not change the index.
    template <typename F>
    void for_each(F&& fn) const {
        for (usize at = 0; at < m_slot_count; ++at) {
            if (m_own[at] != 0) fn(m_own[at] & kNumberMask);
        }
    }

    void clear() noexcept {
        m_own.reset();
        m_slots = kNoSlots;
        m_mask = 0;
        m_slot_count = m_size = 0;
    }

private:
    static constexpr u32 kNumberMask = (1u << kNodeNumberBits) - 1;
    static constexpr u32 kTagBits = 4;
    static constexpr u32 kTagMask = (1u << kTagBits) - 1;
    /// The distance of a mark that says "this far or further".
    static constexpr u32 kFar = (1u << (32 - kNodeNumberBits - kTagBits)) - 1;
    /// What an index without storage reads: one empty slot.
    static constexpr u32 kNoSlots[1] = {0};

    /// The slot comes from the bits above 32, the tag from those below. Blocks
    /// of the same 128 bytes of code get neighbouring slots, as code that runs
    /// together is looked up together.
    [[nodiscard]] static u64 hash_of(GuestAddr addr) noexcept {
        return (addr >> 7) * 0x9E3779B97F4A7C15ull + ((addr >> 4) << 32) + (addr << 28);
    }
    [[nodiscard]] static u32 tag_of(u64 hash) noexcept {
        return static_cast<u32>(hash >> 28) & kTagMask;
    }
    [[nodiscard]] static u32 mark(u32 distance, u32 tag) noexcept {
        return (distance < kFar ? distance : kFar) << kTagBits | tag;
    }
    [[nodiscard]] u32 home(u64 hash) const noexcept {
        return static_cast<u32>(hash >> 32) & m_mask;
    }
    [[nodiscard]] u32 slot_of(GuestAddr addr, u32 number) const noexcept {
        u32 at = home(hash_of(addr));
        while ((m_own[at] & kNumberMask) != number) at = (at + 1) & m_mask;
        return at;
    }
    void enter(GuestAddr addr, u32 number) noexcept {
        const u64 hash = hash_of(addr);
        u32 at = home(hash);
        u32 distance = 0;
        for (; m_own[at] != 0; at = (at + 1) & m_mask) ++distance;
        m_own[at] = mark(distance, tag_of(hash)) << kNodeNumberBits | number;
    }
    template <typename AddressOf>
    void grow(const AddressOf& address_of) {
        const usize old_count = m_slot_count;
        const usize count = old_count == 0 ? 64 : old_count * 2;
        const std::unique_ptr<u32[]> old =
            std::exchange(m_own, std::make_unique<u32[]>(count));
        m_slots = m_own.get();
        m_slot_count = count;
        m_mask = static_cast<u32>(count - 1);
        for (usize at = 0; at < old_count; ++at) {
            const u32 number = old[at] & kNumberMask;
            if (number != 0) enter(address_of(number), number);
        }
    }

    const u32* m_slots{kNoSlots};
    std::unique_ptr<u32[]> m_own;
    u32 m_mask{0};
    usize m_slot_count{0};
    usize m_size{0};
};

}  // namespace vitreo::cpu::jit
