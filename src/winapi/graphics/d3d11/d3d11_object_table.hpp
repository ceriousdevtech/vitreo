// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d11_object_table.hpp
/// @brief Object identity and record lifetime for D3D11Manager.
///
///
///  - ObjectTable: one per manager. The slot index (guest object address ->
///    {tag, rec, key}), the table lock, the retire epoch.
///  - RecordPool<T>: type-stable storage for one record kind. Slabs are never
///    freed; a record cell is recycled only within its own kind, and only
///    after it has sat on the retire list for two retire epochs.
///  - ObjectMap<T>: the only way to reach a kind's records. There is no raw
///    map access, so every site goes through find_live / emplace / erase /
///    entries, which keeps each one enumerable by the compiler.
///
/// Readers (find_live, contains, try_retain) are lock-free: acquire-load the
/// slot tag, load rec and key, check kind, key and gen, then re-check the tag.
/// Writers (emplace, erase, entries, clear) hold the table lock, a short
/// os_unfair_lock that is never held across guest calls, backend calls, or a
/// record's destructor's side effects beyond the record itself.
///
/// Insert: the record is fully built in its cell, then rec and key are
/// stored, then the tag is store-released: an acquire reader sees a complete
/// record. Inserting into one slot never moves another (no rehash).
/// Erase: under the table lock the slot gen bumps and rec is cleared before
/// the record is destroyed and its cell goes to the retire list. A stale
/// reader then sees a gen mismatch, or a record in type-stable memory whose
/// count it cannot take from 0 (try_retain), and never touches freed memory.
///
/// Slots are 64 bytes (the object arena's allocation unit, 0x40) over a
/// directory of 256 KiB chunks. A key that shares a slot with a live record
/// of another key (an internal key such as a domain shader's hidden vertex
/// shader, `hidden | 1`) lives in its kind's overflow list instead, which is
/// searched under the table lock only while that kind has overflow entries.
///
/// Iteration order is insertion order (deterministic; std::unordered_map's
/// order was unspecified). entries() is a snapshot taken under the table
/// lock, so a loop body may erase the entry it is visiting.
#pragma once

#include <vitreo/common.hpp>

#include "winapi/graphics/common/graphics_locks.hpp"
#include "winapi/graphics/d3d11/d3d11_record_header.hpp"

#include <os/lock.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline d3d11 {

/// The kind byte of a slot tag. 0 is a free slot.
enum class ObjectKind : u8 {
    None = 0,
    Buffer,
    Texture,
    ShaderResourceView,
    UnorderedAccessView,
    RenderTargetView,
    DepthStencilView,
    VertexShader,
    PixelShader,
    ComputeShader,
    GeometryShader,
    HullShader,
    DomainShader,
    InputLayout,
    BlendState,
    RasterizerState,
    DepthStencilState,
    SamplerState,
    Query,
    Fence,
    CommandList,
    ClassLinkage,
    ClassInstance,
    DeviceContextState,
    SwapChain,
    SubresourceSurface,
    DeferredContext,
    Count,
};

/// Slot tag layout: kind:8 | gen:40 | facet-layout:8 (facet byte reserved
/// for the device/interface facet entries; 0 for every record kind here).
struct SlotTag {
    static constexpr unsigned kKindShift = 56;
    static constexpr unsigned kGenShift = 8;
    static constexpr u64 kGenMask = (u64{1} << 40) - 1;

    static constexpr u64 pack(ObjectKind kind, u64 gen, u8 facet = 0) {
        return (u64{static_cast<u8>(kind)} << kKindShift) |
               ((gen & kGenMask) << kGenShift) | u64{facet};
    }
    static constexpr ObjectKind kind(u64 tag) {
        return static_cast<ObjectKind>(tag >> kKindShift);
    }
    static constexpr u64 gen(u64 tag) { return (tag >> kGenShift) & kGenMask; }
};

class ObjectTable;

/// A leaf lock of the D3D11 lock order (DeviceCS ->
/// ContextLane -> DXGI lock -> ObjectTable -> leaf locks -> backend locks):
/// short, never held across a guest call, a backend call that can block,
/// or another leaf lock. Use with LeafLock::Guard.
class LeafLock {
public:
    LeafLock() noexcept = default;
    LeafLock(const LeafLock&) = delete;
    LeafLock& operator=(const LeafLock&) = delete;
    void lock() const noexcept {
        os_unfair_lock_lock(&m_lock);
        graphics_locks::rank_acquired(graphics_locks::Rank::Leaf);
    }
    void unlock() const noexcept {
        graphics_locks::rank_released(graphics_locks::Rank::Leaf);
        os_unfair_lock_unlock(&m_lock);
    }
    class Guard {
    public:
        explicit Guard(const LeafLock& lock) noexcept : m_lock(lock) {
            m_lock.lock();
        }
        ~Guard() { m_lock.unlock(); }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;

    private:
        const LeafLock& m_lock;
    };

private:
    mutable os_unfair_lock m_lock = OS_UNFAIR_LOCK_INIT;
};

/// A LeafLock inside a record: records are moved into their pool cell and
/// copied, so a copy or a move is a fresh, unlocked lock (never copied while
/// held).
class RecordLock : public LeafLock {
public:
    RecordLock() noexcept = default;
    RecordLock(const RecordLock&) noexcept : LeafLock() {}
    RecordLock& operator=(const RecordLock&) noexcept { return *this; }
};

/// RAII holder of the table lock.
class ObjectTableLock {
public:
    explicit ObjectTableLock(const ObjectTable& table) noexcept;
    ~ObjectTableLock();
    ObjectTableLock(const ObjectTableLock&) = delete;
    ObjectTableLock& operator=(const ObjectTableLock&) = delete;

private:
    os_unfair_lock* m_lock;
};

/// The shared slot index, table lock and retire epoch.
class ObjectTable {
public:
    struct Slot {
        std::atomic<u64> tag{0};
        std::atomic<void*> rec{nullptr};
        std::atomic<GuestAddr> key{0};
    };

    static constexpr unsigned kSlotShift = 6;   // 0x40-byte object slots
    static constexpr unsigned kChunkShift = 18; // 256 KiB chunks
    static constexpr usize kSlotsPerChunk = usize{1}
                                            << (kChunkShift - kSlotShift);
    /// Retirements after which the epoch advances by itself when no
    /// immediate context submits.
    static constexpr usize kIdleRetireBatch = 1024;

    ObjectTable()
        : m_id(next_table_id()) {
        m_directory.store(new_directory(256), std::memory_order_release);
    }
    ~ObjectTable() {
        for (PinRecord* pin = m_pins; pin != nullptr;) {
            PinRecord* next = pin->next;
            delete pin;
            pin = next;
        }
        for (Directory* d : m_old_directories) destroy_directory(d);
        destroy_directory(m_directory.load(std::memory_order_relaxed));
    }
    ObjectTable(const ObjectTable&) = delete;
    ObjectTable& operator=(const ObjectTable&) = delete;

    /// The slot that names @p address, or nullptr (lock-free).
    [[nodiscard]] Slot* find_slot(GuestAddr address) const noexcept {
        const Directory* dir = m_directory.load(std::memory_order_acquire);
        const u64 chunk_key = chunk_of(address) + 1; // 0 = empty entry
        const usize mask = dir->capacity - 1;
        for (usize i = hash(chunk_key) & mask;; i = (i + 1) & mask) {
            const u64 key = dir->entries[i].key.load(std::memory_order_acquire);
            if (key == 0) return nullptr;
            if (key == chunk_key) {
                Chunk* chunk =
                    dir->entries[i].chunk.load(std::memory_order_acquire);
                return &chunk->slots[slot_in_chunk(address)];
            }
        }
    }

    /// The kind of the record published in @p address's slot under exactly
    /// that key, else ObjectKind::None (lock-free; overflow keys are not
    /// reported, so None means "ask the maps").
    [[nodiscard]] ObjectKind kind_of(GuestAddr address) const noexcept {
        const Slot* slot = find_slot(address);
        if (slot == nullptr) return ObjectKind::None;
        const u64 tag = slot->tag.load(std::memory_order_acquire);
        if (slot->key.load(std::memory_order_acquire) != address ||
            slot->tag.load(std::memory_order_acquire) != tag) {
            return ObjectKind::None;
        }
        return SlotTag::kind(tag);
    }

    /// The slot for @p address, creating its chunk (table lock held).
    Slot& slot_locked(GuestAddr address) {
        if (Slot* slot = find_slot(address)) return *slot;
        Directory* dir = m_directory.load(std::memory_order_relaxed);
        if ((dir->used + 1) * 2 > dir->capacity) {
            Directory* grown = new_directory(dir->capacity * 2);
            for (usize i = 0; i < dir->capacity; ++i) {
                const u64 key = dir->entries[i].key.load(std::memory_order_relaxed);
                if (key == 0) continue;
                insert_chunk(grown, key,
                             dir->entries[i].chunk.load(std::memory_order_relaxed));
            }
            m_directory.store(grown, std::memory_order_release);
            // Readers may still walk the old directory: keep it (and its
            // chunks, which the new one shares) until the table dies.
            m_old_directories.push_back(dir);
            dir = grown;
        }
        auto* chunk = new Chunk();
        m_chunks.emplace_back(chunk);
        insert_chunk(dir, chunk_of(address) + 1, chunk);
        return chunk->slots[slot_in_chunk(address)];
    }

    [[nodiscard]] os_unfair_lock* lock_word() const noexcept { return &m_lock; }

    /// The current retire epoch.
    [[nodiscard]] u64 epoch() const noexcept {
        return m_epoch.load(std::memory_order_acquire);
    }
    /// An immediate-context submit (Flush, Present, early submit,
    /// ExecuteCommandList): retired records older than two epochs may be
    /// recycled.
    void advance_epoch() noexcept {
        ObjectTableLock lock(*this);
        advance_epoch_locked();
    }
    /// Holds the retire epoch back for this thread:
    /// while pinned, no record retired at or after the epoch the outermost
    /// pin observed is recycled, so a lock-free reader that stalls
    /// (find_live, try_retain) never sees its cell rebuilt for another key.
    /// Recursive per thread; every guest entry pins.
    void pin() noexcept {
        PinRecord& record = pin_record();
        if (record.depth++ != 0) return;
        record.epoch.store(m_epoch.load(std::memory_order_seq_cst),
                           std::memory_order_seq_cst);
    }
    void unpin() noexcept {
        PinRecord& record = pin_record();
        if (record.depth == 0 || --record.depth != 0) return;
        record.epoch.store(kUnpinned, std::memory_order_release);
    }
    /// The oldest epoch a pinned thread observed, or the current epoch
    /// (table lock held). A record retired at epoch r may be recycled only
    /// once r + 2 <= epoch() and r < reclaim_horizon_locked().
    [[nodiscard]] u64 reclaim_horizon_locked() const noexcept {
        u64 horizon = m_epoch.load(std::memory_order_seq_cst) + 1;
        for (const PinRecord* pin = m_pins; pin != nullptr; pin = pin->next) {
            const u64 at = pin->epoch.load(std::memory_order_seq_cst);
            if (at < horizon) horizon = at;
        }
        return horizon;
    }

    /// Notes one retirement (table lock held); returns its epoch.
    u64 note_retirement_locked() noexcept {
        if (++m_retired_since_advance >= kIdleRetireBatch) {
            advance_epoch_locked();
        }
        return m_epoch.load(std::memory_order_relaxed);
    }

private:
    static constexpr u64 kUnpinned = ~u64{0};
    struct PinRecord {
        std::atomic<u64> epoch{kUnpinned};
        u32 depth{0};
        PinRecord* next{nullptr};
    };
    static u64 next_table_id() noexcept {
        static std::atomic<u64> next{1};
        return next.fetch_add(1, std::memory_order_relaxed);
    }
    /// This thread's pin record for this table: a few-entry thread cache
    /// keyed by the table's process-unique id (a table re-created at a
    /// reused address gets a new id), then a registration under the table
    /// lock. Records live until the table dies.
    PinRecord& pin_record() noexcept {
        struct CacheEntry {
            u64 id{0};
            PinRecord* record{nullptr};
        };
        thread_local std::array<CacheEntry, 8> cache{};
        thread_local usize victim{0};
        for (CacheEntry& entry : cache) {
            if (entry.id == m_id) return *entry.record;
        }
        auto* record = new PinRecord();
        {
            ObjectTableLock lock(*this);
            record->next = m_pins;
            m_pins = record;
        }
        CacheEntry& slot = cache[victim++ % cache.size()];
        // An evicted entry's record stays registered, unpinned (depth 0 is
        // the only state an entry is evicted in: a thread pins at most a
        // few tables at once).
        slot = {m_id, record};
        return *record;
    }

    struct Chunk {
        Slot slots[kSlotsPerChunk];
    };
    struct DirEntry {
        std::atomic<u64> key{0};
        std::atomic<Chunk*> chunk{nullptr};
    };
    struct Directory {
        usize capacity{0};
        usize used{0};
        DirEntry* entries{nullptr};
    };

    static u64 chunk_of(GuestAddr a) noexcept { return u64{a} >> kChunkShift; }
    static usize slot_in_chunk(GuestAddr a) noexcept {
        return static_cast<usize>((u64{a} >> kSlotShift) & (kSlotsPerChunk - 1));
    }
    static usize hash(u64 k) noexcept {
        k ^= k >> 33;
        k *= 0xff51afd7ed558ccdull;
        k ^= k >> 33;
        return static_cast<usize>(k);
    }
    static Directory* new_directory(usize capacity) {
        auto* d = new Directory();
        d->capacity = capacity;
        d->entries = new DirEntry[capacity];
        return d;
    }
    static void destroy_directory(Directory* d) {
        if (d == nullptr) return;
        delete[] d->entries;
        delete d;
    }
    static void insert_chunk(Directory* dir, u64 key, Chunk* chunk) {
        const usize mask = dir->capacity - 1;
        for (usize i = hash(key) & mask;; i = (i + 1) & mask) {
            if (dir->entries[i].key.load(std::memory_order_relaxed) == 0) {
                dir->entries[i].chunk.store(chunk, std::memory_order_relaxed);
                dir->entries[i].key.store(key, std::memory_order_release);
                ++dir->used;
                return;
            }
        }
    }
    void advance_epoch_locked() noexcept {
        m_retired_since_advance = 0;
        m_epoch.fetch_add(1, std::memory_order_acq_rel);
    }

    mutable os_unfair_lock m_lock = OS_UNFAIR_LOCK_INIT;
    std::atomic<Directory*> m_directory{nullptr};
    std::vector<Directory*> m_old_directories;
    std::vector<std::unique_ptr<Chunk>> m_chunks;
    std::atomic<u64> m_epoch{0};
    usize m_retired_since_advance{0};
    u64 m_id{0};
    PinRecord* m_pins{nullptr};
};

inline ObjectTableLock::ObjectTableLock(const ObjectTable& table) noexcept
    : m_lock(table.lock_word()) {
    os_unfair_lock_lock(m_lock);
    graphics_locks::rank_acquired(graphics_locks::Rank::ObjectTable);
}
inline ObjectTableLock::~ObjectTableLock() {
    graphics_locks::rank_released(graphics_locks::Rank::ObjectTable);
    os_unfair_lock_unlock(m_lock);
}

/// Type-stable storage for one record kind.
template <typename T>
class RecordPool {
public:
    struct Cell {
        /// First member: a T* converts back to its cell.
        union {
            T value;
        };
        GuestAddr key{0};
        /// Insertion-order list of live cells.
        Cell* prev{nullptr};
        Cell* next{nullptr};
        /// Free-list / retire-list link.
        Cell* link{nullptr};
        u64 retire_epoch{0};
        /// The slot gen this cell was published under.
        u64 gen{0};
        /// Bumped by every publish: a snapshot entry names one lifetime.
        u64 incarnation{0};
        bool live{false};
        bool overflow{false};

        Cell() noexcept {}
        ~Cell() {}
    };

    static constexpr usize kSlabCells = 64;

    /// An insertion-order snapshot of a map's live records. Iteration skips
    /// an entry whose record was erased after the snapshot (a loop body may
    /// release other records), and never visits records inserted after it.
    template <typename R>
    class Snapshot {
    public:
        struct Entry {
            GuestAddr first;
            R& second;
        };
        struct Item {
            Entry entry;
            Cell* cell;
            u64 incarnation;
            [[nodiscard]] bool alive() const noexcept {
                return cell->live && cell->incarnation == incarnation;
            }
        };
        class iterator {
        public:
            iterator(const Item* at, const Item* end) noexcept
                : m_at(at), m_end(end) { skip(); }
            const Entry& operator*() const noexcept { return m_at->entry; }
            const Entry* operator->() const noexcept { return &m_at->entry; }
            iterator& operator++() noexcept {
                ++m_at;
                skip();
                return *this;
            }
            bool operator==(const iterator& o) const noexcept {
                return m_at == o.m_at;
            }
            bool operator!=(const iterator& o) const noexcept {
                return m_at != o.m_at;
            }

        private:
            void skip() noexcept {
                while (m_at != m_end && !m_at->alive()) ++m_at;
            }
            const Item* m_at;
            const Item* m_end;
        };

        void push(Cell* cell) {
            m_items.push_back(Item{Entry{cell->key, cell->value}, cell,
                                   cell->incarnation});
        }
        void reserve(usize n) { m_items.reserve(n); }
        [[nodiscard]] iterator begin() const noexcept {
            return {m_items.data(), m_items.data() + m_items.size()};
        }
        [[nodiscard]] iterator end() const noexcept {
            const Item* e = m_items.data() + m_items.size();
            return {e, e};
        }

    private:
        std::vector<Item> m_items;
    };

    RecordPool() = default;
    RecordPool(const RecordPool&) = delete;
    RecordPool& operator=(const RecordPool&) = delete;

    /// A cell to build a record in (table lock held): a recycled one whose
    /// retire epoch is two behind @p epoch, else a fresh one.
    Cell* acquire_locked(u64 epoch, const ObjectTable& table) {
        reclaim_locked(epoch, table);
        if (m_free != nullptr) {
            Cell* cell = m_free;
            m_free = cell->link;
            cell->link = nullptr;
            return cell;
        }
        if (m_slab_used == kSlabCells || m_slabs.empty()) {
            m_slabs.emplace_back(new Cell[kSlabCells]);
            m_slab_used = 0;
        }
        return &m_slabs.back()[m_slab_used++];
    }
    /// A destroyed record's cell (table lock held).
    void retire_locked(Cell* cell, u64 epoch) {
        cell->retire_epoch = epoch;
        cell->link = nullptr;
        if (m_retired_tail != nullptr) {
            m_retired_tail->link = cell;
        } else {
            m_retired_head = cell;
        }
        m_retired_tail = cell;
    }
    /// A cell never published (its construction was abandoned).
    void release_unpublished_locked(Cell* cell) {
        cell->link = m_free;
        m_free = cell;
    }

    /// The cell holding @p value (the union member sits at offset 0).
    static Cell* cell_of(const T* value) noexcept {
        return reinterpret_cast<Cell*>(const_cast<T*>(value));
    }

private:

    void reclaim_locked(u64 epoch, const ObjectTable& table) {
        if (m_retired_head == nullptr ||
            m_retired_head->retire_epoch + 2 > epoch) {
            return;
        }
        const u64 horizon = table.reclaim_horizon_locked();
        while (m_retired_head != nullptr &&
               m_retired_head->retire_epoch + 2 <= epoch &&
               m_retired_head->retire_epoch < horizon) {
            Cell* cell = m_retired_head;
            m_retired_head = cell->link;
            if (m_retired_head == nullptr) m_retired_tail = nullptr;
            cell->link = m_free;
            m_free = cell;
        }
    }

    std::vector<std::unique_ptr<Cell[]>> m_slabs;
    usize m_slab_used{0};
    Cell* m_free{nullptr};
    Cell* m_retired_head{nullptr};
    Cell* m_retired_tail{nullptr};
};

/// One record kind's view of the table: the only access path to its
/// records.
template <typename T>
class ObjectMap {
    using Pool = RecordPool<T>;
    using Cell = typename Pool::Cell;

public:
    /// Snapshot entries: `first` is the key, `second` the record (the
    /// std::pair spelling keeps structured bindings readable).
    using Snapshot = typename Pool::template Snapshot<T>;
    using ConstSnapshot = typename Pool::template Snapshot<const T>;
    using Entry = typename Snapshot::Entry;

    ObjectMap(ObjectTable& table, ObjectKind kind) noexcept
        : m_table(table), m_kind(kind) {}
    ObjectMap(const ObjectMap&) = delete;
    ObjectMap& operator=(const ObjectMap&) = delete;
    ~ObjectMap() {
        for (Cell* cell = m_head; cell != nullptr; cell = cell->next) {
            cell->value.~T();
            cell->live = false;
        }
    }

    [[nodiscard]] ObjectKind kind() const noexcept { return m_kind; }

    /// The live record named by @p key, or nullptr (lock-free).
    [[nodiscard]] T* find_live(GuestAddr key) noexcept {
        return const_cast<T*>(std::as_const(*this).find_live(key));
    }
    [[nodiscard]] const T* find_live(GuestAddr key) const noexcept {
        if (Cell* cell = find_cell(key)) return &cell->value;
        return nullptr;
    }
    [[nodiscard]] bool contains(GuestAddr key) const noexcept {
        return find_cell(key) != nullptr;
    }
    /// The live record named by @p key; aborts when there is none (what
    /// std::unordered_map::at does in this -fno-exceptions build).
    [[nodiscard]] T& at(GuestAddr key) {
        return const_cast<T&>(std::as_const(*this).at(key));
    }
    [[nodiscard]] const T& at(GuestAddr key) const {
        if (const T* value = find_live(key)) return *value;
        std::fprintf(stderr, "[d3d11] ObjectMap::at: no live record at 0x%llx\n",
                     static_cast<unsigned long long>(key));
        std::abort();
    }
    /// The key a live record of this map is stored under.
    [[nodiscard]] GuestAddr key_of(const T& value) const noexcept {
        return Pool::cell_of(&value)->key;
    }

    /// Takes one internal reference on the live record named by @p key
    /// unless its count is already 0 (CAS increment-if-nonzero), then checks
    /// that the cell is still the one published for @p key; returns the
    /// record or nullptr.
    ///
    /// A count is only ever taken from a non-zero value, and a record is
    /// destroyed only after its count reached 0, so a cell that is still
    /// published for @p key after the increment is that live record (even
    /// if it was recycled for the same key in between). The one case that
    /// releases again is a cell recycled for ANOTHER key while this reader
    /// was stalled across two retire epochs; ObjectTable::pin (every guest
    /// entry) holds the epoch back, so that cannot happen to a pinned
    /// reader.
    T* try_retain(GuestAddr key) noexcept {
        Cell* cell = find_cell(key);
        if (cell == nullptr) return nullptr;
        if (!cell->value.ref_count.retain_if_nonzero()) return nullptr;
        if (find_cell(key) == cell) return &cell->value;
        (void)cell->value.ref_count.release();
        return nullptr;
    }

    /// Inserts @p value under @p key unless the key is live (then nothing
    /// changes, as std::unordered_map::emplace). Returns the record under
    /// the key and whether it was inserted.
    std::pair<T*, bool> emplace(GuestAddr key, T&& value) {
        ObjectTableLock lock(m_table);
        if (Cell* existing = find_cell(key, /*locked=*/true)) {
            return {&existing->value, false};
        }
        Cell* cell = m_pool.acquire_locked(m_table.epoch(), m_table);
        ::new (static_cast<void*>(&cell->value)) T(std::move(value));
        publish_locked(cell, key);
        return {&cell->value, true};
    }
    std::pair<T*, bool> emplace(GuestAddr key, const T& value) {
        T copy(value);
        return emplace(key, std::move(copy));
    }

    /// Removes and destroys the record under @p key; false if there was none.
    bool erase(GuestAddr key) {
        Cell* cell = nullptr;
        {
            ObjectTableLock lock(m_table);
            cell = find_cell(key, /*locked=*/true);
            if (cell == nullptr) return false;
            unpublish_locked(cell);
        }
        // Destroy outside the table lock (a record's members may release
        // backend objects), then retire the cell.
        cell->value.~T();
        ObjectTableLock lock(m_table);
        m_pool.retire_locked(cell, m_table.note_retirement_locked());
        return true;
    }
    /// Erases every record @p pred(key, record) selects, in insertion order.
    template <typename Pred>
    usize erase_if(Pred&& pred) {
        usize erased = 0;
        for (const Entry& entry : entries()) {
            if (pred(entry.first, entry.second)) {
                erased += erase(entry.first) ? 1 : 0;
            }
        }
        return erased;
    }
    void clear() {
        for (const Entry& entry : entries()) (void)erase(entry.first);
    }

    [[nodiscard]] usize size() const noexcept {
        return m_size.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }

    /// Every live record in insertion order, snapshotted under the table
    /// lock (see RecordPool::Snapshot).
    [[nodiscard]] Snapshot entries() {
        Snapshot out;
        ObjectTableLock lock(m_table);
        out.reserve(m_size.load(std::memory_order_relaxed));
        for (Cell* cell = m_head; cell != nullptr; cell = cell->next) {
            out.push(cell);
        }
        return out;
    }
    [[nodiscard]] ConstSnapshot entries() const {
        ConstSnapshot out;
        ObjectTableLock lock(m_table);
        out.reserve(m_size.load(std::memory_order_relaxed));
        for (Cell* cell = m_head; cell != nullptr; cell = cell->next) {
            out.push(cell);
        }
        return out;
    }
    /// The first record in insertion order @p pred(key, record) selects,
    /// or nullptr.
    template <typename Pred>
    T* find_first(Pred&& pred) {
        for (const Entry& entry : entries()) {
            if (pred(entry.first, entry.second)) return &entry.second;
        }
        return nullptr;
    }

    /// The slot gen @p key is published under (tests: monotonic gens).
    [[nodiscard]] u64 gen_of(GuestAddr key) const noexcept {
        return SlotTag::gen(slot_tag(key));
    }

private:
    u64 slot_tag(GuestAddr key) const noexcept {
        if (ObjectTable::Slot* slot = m_table.find_slot(key)) {
            return slot->tag.load(std::memory_order_acquire);
        }
        return 0;
    }

    Cell* find_cell(GuestAddr key, bool locked = false) const noexcept {
        if (key == 0) return nullptr;
        if (ObjectTable::Slot* slot = m_table.find_slot(key)) {
            const u64 tag = slot->tag.load(std::memory_order_acquire);
            if (SlotTag::kind(tag) == m_kind) {
                void* rec = slot->rec.load(std::memory_order_acquire);
                const GuestAddr slot_key =
                    slot->key.load(std::memory_order_acquire);
                if (rec != nullptr && slot_key == key &&
                    slot->tag.load(std::memory_order_acquire) == tag) {
                    return static_cast<Cell*>(rec);
                }
            }
        }
        if (m_overflow_count.load(std::memory_order_acquire) == 0) {
            return nullptr;
        }
        // Rare: an internal key that shares a 64-byte slot with another
        // object. Searched under the table lock (writers already hold it).
        if (locked) return find_overflow_locked(key);
        ObjectTableLock lock(m_table);
        return find_overflow_locked(key);
    }
    Cell* find_overflow_locked(GuestAddr key) const noexcept {
        for (Cell* cell : m_overflow) {
            if (cell->key == key) return cell;
        }
        return nullptr;
    }

    void publish_locked(Cell* cell, GuestAddr key) {
        cell->key = key;
        ++cell->incarnation;
        cell->live = true;
        cell->overflow = false;
        ObjectTable::Slot& slot = m_table.slot_locked(key);
        const u64 tag = slot.tag.load(std::memory_order_relaxed);
        if (SlotTag::kind(tag) == ObjectKind::None) {
            const u64 gen = SlotTag::gen(tag) + 1;
            cell->gen = gen;
            slot.key.store(key, std::memory_order_relaxed);
            slot.rec.store(cell, std::memory_order_relaxed);
            slot.tag.store(SlotTag::pack(m_kind, gen),
                           std::memory_order_release);
        } else {
            cell->overflow = true;
            m_overflow.push_back(cell);
            m_overflow_count.store(m_overflow.size(),
                                   std::memory_order_release);
        }
        link_locked(cell);
    }
    void unpublish_locked(Cell* cell) {
        if (cell->overflow) {
            for (usize i = 0; i < m_overflow.size(); ++i) {
                if (m_overflow[i] == cell) {
                    m_overflow.erase(m_overflow.begin() +
                                     static_cast<std::ptrdiff_t>(i));
                    break;
                }
            }
            m_overflow_count.store(m_overflow.size(),
                                   std::memory_order_release);
        } else {
            ObjectTable::Slot& slot = m_table.slot_locked(cell->key);
            const u64 tag = slot.tag.load(std::memory_order_relaxed);
            // Gen bump and rec cleared before the record is destroyed.
            slot.tag.store(SlotTag::pack(ObjectKind::None,
                                         SlotTag::gen(tag) + 1),
                           std::memory_order_release);
            slot.rec.store(nullptr, std::memory_order_release);
            slot.key.store(0, std::memory_order_release);
        }
        cell->live = false;
        unlink_locked(cell);
    }
    void link_locked(Cell* cell) {
        cell->next = nullptr;
        cell->prev = m_tail;
        if (m_tail != nullptr) {
            m_tail->next = cell;
        } else {
            m_head = cell;
        }
        m_tail = cell;
        m_size.fetch_add(1, std::memory_order_release);
    }
    void unlink_locked(Cell* cell) {
        if (cell->prev != nullptr) {
            cell->prev->next = cell->next;
        } else {
            m_head = cell->next;
        }
        if (cell->next != nullptr) {
            cell->next->prev = cell->prev;
        } else {
            m_tail = cell->prev;
        }
        cell->prev = cell->next = nullptr;
        m_size.fetch_sub(1, std::memory_order_release);
    }

    ObjectTable& m_table;
    const ObjectKind m_kind;
    Pool m_pool;
    Cell* m_head{nullptr};
    Cell* m_tail{nullptr};
    std::atomic<usize> m_size{0};
    std::vector<Cell*> m_overflow;
    std::atomic<usize> m_overflow_count{0};
};

} // namespace vitreo::winapi::d3d11
