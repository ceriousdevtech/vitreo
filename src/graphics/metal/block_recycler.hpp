// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file block_recycler.hpp
/// @brief A process-wide cache of large allocations, and the allocator that
///        routes a container's large allocations through it.
///
/// The Metal submit queue records its op lists into a std::deque<Op>. An Op
/// is ~3.4 KB, so libc++ gives the deque 16-op blocks of ~54 KB: each one a
/// large-size-class malloc that maps and accounts its pages
/// (mach_vm_reclaim), made on the recording thread and freed on the encode
/// thread, several hundred times a frame -- ~4% of the render thread at a
/// the menu. The blocks all have one size, so the thread that frees
/// one gives it back here and the next recording takes it.
///
/// By default only allocations of at least kMinBytes are cached; malloc's own
/// caches serve smaller ones well, except when one thread allocates and
/// another frees, a fixed size, thousands of times a frame (the per-draw
/// push constants), which opt in with a lower threshold. A cached block
/// satisfies only a request of exactly its own size.
///
/// Every recording thread comes here for each draw, so the cache is split in
/// kStripes parts with a lock each. A thread gives to its own part and takes
/// from it first; it looks in the others when its own has no such block (one
/// thread records, another frees). A part always may hold its share of
/// kMaxCachedBytes, and more while the parts together stay below that.
///
/// Small blocks change hands several at a time. A thread keeps a few of each
/// size for its own next requests (its stash, returned when the thread ends):
/// one that takes a block takes more with it, and what it frees it gets back
/// first. A thread that frees a whole list for others to reuse does it inside
/// a GiveBatch, which fills no stash. Either way the lock is taken once for
/// kBatchBlocks blocks, not twice for each.

#include <core/sync/spin_rwlock.hpp>
#include <vitreo/ab_cycle.hpp>
#include <vitreo/common.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

namespace vitreo::graphics {

class BlockRecycler {
    /// The most blocks one lock moves, and the most bytes: a large block
    /// always moves alone.
    static constexpr usize kBatchBlocks = 32;
    static constexpr usize kBatchBytes = usize{128} << 10;
    /// Blocks of one size in a thread's own hands.
    struct Hand {
        usize bytes{0};
        usize count{0};
        std::array<void*, kBatchBlocks> blocks;
    };

public:
    static constexpr usize kMinBytes = 16 * 1024;
    static constexpr usize kMaxCachedBytes = usize{64} << 20;

    struct Stats {
        u64 fresh{0};     ///< cacheable requests no cached block satisfied
        u64 reused{0};    ///< requests served from the cache
        u64 released{0};  ///< blocks freed because the cache was full
        usize cached_bytes{0};  ///< in the shared parts: any thread may take them
    };

    /// While one lives, the blocks this thread frees are given back several at
    /// a time; the last of them when it ends.
    class GiveBatch {
    public:
        GiveBatch() noexcept : m_outer(giving()) {
            if (m_outer == nullptr) giving() = this;
        }
        ~GiveBatch() {
            if (m_outer != nullptr) return;
            giving() = nullptr;
            for (Hand& hand : m_hands) give_hand(hand);
        }
        GiveBatch(const GiveBatch&) = delete;
        GiveBatch& operator=(const GiveBatch&) = delete;

    private:
        friend class BlockRecycler;
        GiveBatch* const m_outer;
        std::array<Hand, 8> m_hands;
    };

    /// A cached block of exactly @p bytes, or nullptr.
    [[nodiscard]] static void* take(usize bytes) noexcept {
        Stash* const stash = batch_of(bytes) < 2 ? nullptr : own_stash();
        if (stash == nullptr) return take_shared(bytes, nullptr);
        // The hand for this size, else an empty one, else the first's blocks
        // make room.
        Hand* hand = hand_for(stash->hands, bytes);
        if (hand == nullptr) {
            hand = &stash->hands[0];
            give_hand(*hand);
        }
        if (hand->count == 0) {
            hand->bytes = bytes;
            return take_shared(bytes, hand);
        }
        ++stash->reused;
        void* const block = hand->blocks[--hand->count];
        if (hand->count != 0) fetch_ahead(hand->blocks[hand->count - 1], bytes);
        return block;
    }

    /// Keep @p block for reuse. False: the cache is full, or has no bin for
    /// this size, and the caller frees the block itself.
    [[nodiscard]] static bool give(void* block, usize bytes) noexcept {
        const usize batch = batch_of(bytes);
        GiveBatch* const giver = giving();
        Stash* const stash = batch < 2 || giver != nullptr ? nullptr : own_stash();
        if (batch < 2 || (giver == nullptr && stash == nullptr)) return give_shared(&block, 1, bytes) == 1;
        Hand* hand = hand_for(giver != nullptr ? giver->m_hands : stash->hands, bytes);
        if (hand == nullptr) {
            hand = giver != nullptr ? &giver->m_hands[0] : &stash->hands[0];
            give_hand(*hand);
        }
        if (hand->count == batch) give_hand(*hand);
        hand->bytes = bytes;
        hand->blocks[hand->count++] = block;
        return true;
    }

    /// Of all threads together, but of what the stashes served only the
    /// caller's.
    [[nodiscard]] static Stats stats() noexcept {
        Stats sum;
        for (State& s : stripes()) {
            std::lock_guard<SpinRwLock> lock(s.mu);
            sum.fresh += s.fresh;
            sum.reused += s.reused;
            sum.released += s.released;
            sum.cached_bytes += s.cached.load(std::memory_order_relaxed);
        }
        if (const Stash* const stash = own_stash()) sum.reused += stash->reused;
        return sum;
    }

    /// Tests only: free every cached block, this thread's stash included.
    static void drain_for_test() noexcept {
        if (Stash* const stash = own_stash()) {
            for (Hand& hand : stash->hands) give_hand(hand);
        }
        for (State& s : stripes()) {
            std::lock_guard<SpinRwLock> lock(s.mu);
            for (Bin& bin : s.bins) {
                for (void* block : bin.blocks) ::operator delete(block);
                bin.blocks.clear();
                bin.bytes = 0;
            }
            s.cached.store(0, std::memory_order_relaxed);
        }
    }

private:
    struct Stash {
        std::array<Hand, 8> hands;
        /// Requests served from it, added to the totals when the thread ends.
        u64 reused{0};
        ~Stash() {
            for (Hand& hand : hands) give_hand(hand);
            State& s = stripes()[stripe_of_this_thread()];
            std::lock_guard<SpinRwLock> lock(s.mu);
            s.reused += reused;
            t_stash = nullptr;
            stash_ended() = true;
        }
    };
    /// Null once the thread's destructors have run it down: a container they
    /// destroy later still frees its blocks.
    static Stash* own_stash() noexcept {
        Stash* const stash = t_stash;
        return stash != nullptr ? stash : make_stash();
    }
    [[gnu::noinline]] static Stash* make_stash() noexcept {
        if (stash_ended()) return nullptr;
        thread_local const std::unique_ptr<Stash> stash{new (std::nothrow) Stash};
        return t_stash = stash.get();
    }
    /// The thread's stash once made. Only a pointer: each file that includes
    /// this header adds the storage of a thread-local to every thread.
    static inline constinit thread_local Stash* t_stash = nullptr;
    static bool& stash_ended() noexcept {
        thread_local bool ended = false;
        return ended;
    }
    static GiveBatch*& giving() noexcept {
        thread_local GiveBatch* batch = nullptr;
        return batch;
    }
    static constexpr usize batch_of(usize bytes) noexcept {
        return std::min(kBatchBlocks, kBatchBytes / std::max<usize>(bytes, 1));
    }
    /// The thread that freed a block still has its lines. Asked for one
    /// request ahead, they are here when the next one fills the block; else
    /// its writes wait for them one after the other.
    static void fetch_ahead(const void* block, usize bytes) noexcept {
        constexpr usize kLine = 128, kMost = 4096;
        for (usize at = 0; at < std::min(bytes, kMost); at += kLine) {
            __builtin_prefetch(static_cast<const char*>(block) + at, 1);
        }
    }
    template <usize N>
    static Hand* hand_for(std::array<Hand, N>& hands, usize bytes) noexcept {
        Hand* empty = nullptr;
        for (Hand& hand : hands) {
            if (hand.bytes == bytes) return &hand;
            if (hand.count == 0 && empty == nullptr) empty = &hand;
        }
        return empty;
    }
    /// Gives back all of @p hand; what the cache has no room for is freed.
    static void give_hand(Hand& hand) noexcept {
        for (usize i = give_shared(hand.blocks.data(), hand.count, hand.bytes); i < hand.count; ++i) {
            ::operator delete(hand.blocks[i]);
        }
        hand.count = 0;
    }

    /// One block from the shared parts, or nullptr; with @p more, up to a
    /// batch less one go there as well.
    static void* take_shared(usize bytes, Hand* more) noexcept {
        Stripes& all = stripes();
        const usize mine = stripe_of_this_thread();
        for (usize i = 0; i < kStripes; ++i) {
            State& s = all[(mine + i) % kStripes];
            if (s.cached.load(std::memory_order_relaxed) < bytes) continue;
            std::lock_guard<SpinRwLock> lock(s.mu);
            for (Bin& bin : s.bins) {
                if (bin.bytes != bytes || bin.blocks.empty()) continue;
                const usize moved = more == nullptr ? 1 : std::min(batch_of(bytes), bin.blocks.size());
                void* const block = bin.blocks.back();
                bin.blocks.pop_back();
                for (usize k = 1; k < moved; ++k) {
                    more->blocks[more->count++] = bin.blocks.back();
                    bin.blocks.pop_back();
                }
                s.cached.fetch_sub(moved * bytes, std::memory_order_relaxed);
                ++s.reused;
                return block;
            }
        }
        State& s = all[mine];
        std::lock_guard<SpinRwLock> lock(s.mu);
        ++s.fresh;
        return nullptr;
    }

    /// Puts the first of @p blocks into this thread's part; returns how many
    /// there was room for.
    static usize give_shared(void* const* blocks, usize count, usize bytes) noexcept {
        if (count == 0) return 0;
        Stripes& all = stripes();
        State& s = all[stripe_of_this_thread()];
        std::lock_guard<SpinRwLock> lock(s.mu);
        // Its own bin, else one never used, else any empty one: a bin that
        // is empty only because all its blocks are out in a recording keeps
        // its size while a never-used bin is free.
        Bin* home = nullptr;
        Bin* unused = nullptr;
        Bin* empty = nullptr;
        for (Bin& bin : s.bins) {
            if (bin.bytes == bytes) { home = &bin; break; }
            if (bin.bytes == 0 && unused == nullptr) unused = &bin;
            if (bin.blocks.empty() && empty == nullptr) empty = &bin;
        }
        if (home == nullptr) home = unused != nullptr ? unused : empty;
        const usize held = s.cached.load(std::memory_order_relaxed);
        const usize others = cached_in(all) - held;
        usize room = 0;
        if (home != nullptr) {
            const usize most = std::max(kStripeShare, kMaxCachedBytes - std::min(others, kMaxCachedBytes));
            room = std::min(count, (most - std::min(held, most)) / bytes);
        }
        s.released += count - room;
        if (room == 0) return 0;
        // Built without exceptions: an allocation failure here aborts, as
        // any other operator new failure does.
        home->blocks.insert(home->blocks.end(), blocks, blocks + room);
        home->bytes = bytes;
        s.cached.store(held + room * bytes, std::memory_order_relaxed);
        return room;
    }

    struct Bin {
        usize bytes{0};
        std::vector<void*> blocks;
    };
    static constexpr usize kStripes = 16;
    static constexpr usize kStripeShare = usize{1} << 20;
    struct alignas(128) State {
        /// Held for a few instructions: spins before it sleeps.
        SpinRwLock mu;
        std::array<Bin, 16> bins;
        /// Written under `mu`; read without it to skip an empty part.
        std::atomic<usize> cached{0};
        u64 fresh{0};
        u64 reused{0};
        u64 released{0};
    };
    using Stripes = std::array<State, kStripes>;
    /// Never destroyed: a list may still be freed during static destruction.
    static Stripes& stripes() noexcept {
        static Stripes* const all = new Stripes();
        return *all;
    }
    static usize stripe_of_this_thread() noexcept {
        static std::atomic<usize> next{0};
        thread_local const usize mine = next.fetch_add(1, std::memory_order_relaxed) % kStripes;
        return mine;
    }
    static usize cached_in(const Stripes& all) noexcept {
        usize sum = 0;
        for (const State& s : all) sum += s.cached.load(std::memory_order_relaxed);
        return sum;
    }
};

/// std::allocator-shaped adapter: allocations of at least @p MinBytes go
/// through the recycler, the rest to operator new. Stateless, so every
/// instance compares equal and a container moves between threads in O(1).
/// Under VITREO_AB_CYCLE_S the "off" arm is plain operator new and delete.
template <class T, usize MinBytes = BlockRecycler::kMinBytes>
struct RecyclingAllocator {
    using value_type = T;
    template <class U>
    struct rebind {
        using other = RecyclingAllocator<U, MinBytes>;
    };
    static_assert(alignof(T) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__,
                  "blocks come from the default-aligned operator new");

    RecyclingAllocator() noexcept = default;
    template <class U>
    RecyclingAllocator(const RecyclingAllocator<U, MinBytes>&) noexcept {}

    [[nodiscard]] T* allocate(usize n) {
        const usize bytes = n * sizeof(T);
        if (bytes >= MinBytes &&
            !diagnostics::ab_cycle_off("recycler")) {
            if (void* block = BlockRecycler::take(bytes)) {
                return static_cast<T*>(block);
            }
        }
        return static_cast<T*>(::operator new(bytes));
    }

    void deallocate(T* p, usize n) noexcept {
        const usize bytes = n * sizeof(T);
        if (bytes >= MinBytes &&
            !diagnostics::ab_cycle_off("recycler") &&
            BlockRecycler::give(p, bytes)) {
            return;
        }
        ::operator delete(p);
    }

    template <class U>
    bool operator==(const RecyclingAllocator<U, MinBytes>&) const noexcept {
        return true;
    }
};

}  // namespace vitreo::graphics
