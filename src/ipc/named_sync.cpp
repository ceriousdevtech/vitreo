// SPDX-License-Identifier: LGPL-2.1-only
/// @file named_sync.cpp

#include <cstdlib>
#include "platform/host_address_wait.hpp"
#include "ipc/named_sync.hpp"
#include "ipc/shared_memory.hpp"
#include "core/sync/ntsync.hpp"

#include <algorithm>
#include <atomic>
#include <bitset>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>
#include <libproc.h>
#include <sys/proc.h>
#include <sys/proc_info.h>
#include <unistd.h>

namespace vitreo::ipc {

namespace {
/// The named mutexes this process has open. Never destroyed: threads may rest
/// while the program ends.
struct OpenMutexes {
    std::mutex mu;
    std::vector<const SharedSyncObject*> objects;
};
OpenMutexes& open_mutexes() {
    static OpenMutexes* const mutexes = new OpenMutexes;
    return *mutexes;
}

constexpr std::uint32_t kWaiterSlots = 64;
}

// Control block laid out in shared memory. All mutable state is atomic so the
// object is consumed/released without any cross-process lock (robust to a peer
// dying mid-operation). `magic` gates initialization so a non-creator waits
// until the creator has populated the immutable fields.
struct SharedSyncObject::ControlBlock {
    std::atomic<std::uint32_t> magic;        // 0 until initialized
    std::uint32_t              kind;         // SyncKind
    std::uint32_t              manual_reset; // event only
    std::int32_t               sem_max;      // semaphore only
    std::atomic<std::int32_t>  state;        // event:0/1, sem:count, mutex:0=free/1=held/2=transition
    std::atomic<std::uint32_t> owner_pid;    // mutex
    std::atomic<std::uint32_t> owner_tid;    // mutex
    std::atomic<std::uint32_t> recursion;    // mutex recursion depth
    std::atomic<std::uint32_t> abandoned;    // mutex: next acquisition reports abandonment
    /// Bumped by every state change a waiter could be waiting for, and the
    /// word waiters park on with the kernel's shared address wait. A waiter
    /// reads it, re-checks the object, and sleeps until it changes, so a
    /// peer's SetEvent wakes it directly instead of at the next poll. The
    /// block is one page; appending keeps every older field in place.
    std::atomic<std::uint32_t> wake_gen;
    /// Waiters parked on a WakeSlot rather than on wake_gen (a wait that
    /// also spans process-local objects): (pid << 32) | wake-page offset,
    /// 0 when free. Every wake_gen bump also bumps and wakes each of them.
    std::atomic<std::uint64_t> waiters[kWaiterSlots];
};

namespace {
constexpr std::uint32_t kMagic = 0x56544d53u;  // 'VTMS'
constexpr usize kBlockBytes = 4096;            // one page, room for the block

[[nodiscard]] bool process_is_live(std::uint32_t pid) {
    if (pid == 0) return false;
    // Darwin: kill(pid, 0) succeeds for zombies. Windows reports the mutex
    // abandoned once the owning process has terminated, even if the host
    // has not reaped that pid yet.
    proc_bsdinfo info {};
    const int n = ::proc_pidinfo(static_cast<pid_t>(pid), PROC_PIDTBSDINFO, 0,
                                 &info, static_cast<int>(sizeof(info)));
    if (n == static_cast<int>(sizeof(info))) {
        return info.pbi_status != SZOMB;
    }
    if (::kill(static_cast<pid_t>(pid), 0) == 0) return false;
    return errno == EPERM;
}

constexpr usize kWakePageBytes = 4096;
constexpr std::uint32_t kWakeWords = kWakePageBytes / sizeof(std::uint32_t);

[[nodiscard]] std::string wake_page_name(std::uint32_t pid) {
    return "vtwake:" + std::to_string(pid);
}

[[nodiscard]] std::uint32_t self_pid() noexcept {
    return static_cast<std::uint32_t>(::getpid());
}

/// This process's wake page. Keyed by pid: a forked child is a new process
/// and must not hand out (or be found through) its parent's words.
struct OwnWakePage {
    std::mutex mu;
    std::uint32_t pid = 0;
    std::shared_ptr<SharedMemory> shm;
    std::atomic<std::uint32_t>* words = nullptr;
    std::bitset<kWakeWords> used;
};

OwnWakePage& own_wake_page() {
    // Leaked: a thread may still be parked on one of its words while
    // static destructors run at exit.
    static auto* page = new OwnWakePage();
    return *page;
}

/// Other processes' wake pages, mapped on first wake of one of their words.
struct PeerWakePages {
    struct Page {
        std::shared_ptr<SharedMemory> shm;
        void* map = nullptr;
    };
    std::mutex mu;
    std::unordered_map<std::uint32_t, Page> by_pid;
};

PeerWakePages& peer_wake_pages() {
    static auto* pages = new PeerWakePages();
    return *pages;
}

void bump_and_wake(std::atomic<std::uint32_t>* word) noexcept {
    word->fetch_add(1, std::memory_order_acq_rel);
    (void)::vitreo::platform::address_wake_all(
        word, sizeof(*word), ::vitreo::platform::kAddressWakeShared);
}

void log_wake_page_failure(const char* what, std::uint32_t pid) {
    static std::atomic<bool> logged{false};
    if (logged.exchange(true)) return;
    std::fprintf(stderr, "[vitreo] named sync: cannot %s wake page of pid %u\n",
                 what, pid);
}

/// Bump and wake the WakeSlot at @p offset of @p pid's wake page. False when
/// the entry is stale (that process, or that page, is gone) and the caller
/// should drop it from its table.
bool wake_slot(std::uint32_t pid, std::uint32_t offset) {
    if (offset % sizeof(std::uint32_t) != 0 || offset >= kWakePageBytes) {
        return false;
    }
    const std::uint32_t index = offset / sizeof(std::uint32_t);
    if (pid == self_pid()) {
        OwnWakePage& own = own_wake_page();
        std::atomic<std::uint32_t>* words = nullptr;
        {
            std::lock_guard<std::mutex> lk(own.mu);
            if (own.pid == pid) words = own.words;
        }
        if (words == nullptr) return false;
        bump_and_wake(&words[index]);
        return true;
    }
    PeerWakePages& peers = peer_wake_pages();
    std::lock_guard<std::mutex> lk(peers.mu);
    auto it = peers.by_pid.find(pid);
    if (it == peers.by_pid.end()) {
        auto shm = SharedMemory::create_or_open(wake_page_name(pid),
                                                kWakePageBytes, false);
        void* map = shm ? shm->map_view(0, kWakePageBytes) : nullptr;
        if (map == nullptr) {
            if (!process_is_live(pid)) return false;
            // A live waiter registered this entry after creating its page,
            // so this is a host failure; the waiter is not woken by it.
            log_wake_page_failure(shm ? "map" : "open", pid);
            return true;
        }
        it = peers.by_pid.emplace(pid, PeerWakePages::Page{std::move(shm), map})
                 .first;
    }
    auto* word = static_cast<std::atomic<std::uint32_t>*>(it->second.map) + index;
    word->fetch_add(1, std::memory_order_acq_rel);
    if (::vitreo::platform::address_wake_all(
            word, sizeof(*word), ::vitreo::platform::kAddressWakeShared) == 0) {
        return true;
    }
    // Nobody parked on the word: its waiter is between probes, or its
    // process is gone.
    if (process_is_live(pid)) return true;
    SharedMemory::unmap_view(it->second.map, kWakePageBytes);
    peers.by_pid.erase(it);
    return false;
}

[[nodiscard]] constexpr std::uint64_t waiter_entry(std::uint32_t pid,
                                                   std::uint32_t offset) noexcept {
    return (static_cast<std::uint64_t>(pid) << 32) | offset;
}
}

WakeSlot::WakeSlot() {
    OwnWakePage& own = own_wake_page();
    const std::uint32_t pid = self_pid();
    std::lock_guard<std::mutex> lk(own.mu);
    if (own.pid != pid) {
        own.pid = 0;
        own.words = nullptr;
        own.used.reset();
        own.shm = SharedMemory::create_or_open(wake_page_name(pid),
                                               kWakePageBytes, true);
        void* map = own.shm ? own.shm->map_view(0, kWakePageBytes) : nullptr;
        if (map == nullptr) {
            log_wake_page_failure(own.shm ? "map" : "create", pid);
            own.shm.reset();
            return;
        }
        own.words = static_cast<std::atomic<std::uint32_t>*>(map);
        own.pid = pid;
    }
    for (std::uint32_t i = 0; i < kWakeWords; ++i) {
        if (own.used[i]) continue;
        own.used[i] = true;
        m_word = &own.words[i];
        m_offset = i * static_cast<std::uint32_t>(sizeof(std::uint32_t));
        return;
    }
}

WakeSlot::~WakeSlot() {
    if (!in_page()) return;
    OwnWakePage& own = own_wake_page();
    std::lock_guard<std::mutex> lk(own.mu);
    if (own.pid == self_pid()) {
        own.used[m_offset / sizeof(std::uint32_t)] = false;
    }
}

std::uint32_t WakeSlot::load() const noexcept {
    return m_word->load(std::memory_order_acquire);
}

void WakeSlot::park(std::uint32_t seen, std::uint64_t max_ns, std::uint64_t object) const noexcept {
    const diagnostics::wait_trace::Reason why(
        diagnostics::wait_trace::Kind::SharedObject,
        object != 0 ? object : reinterpret_cast<std::uintptr_t>(m_word));
    if (max_ns == 0) {
        (void)::vitreo::platform::address_wait(
            m_word, seen, sizeof(*m_word), ::vitreo::platform::kAddressWaitShared);
        return;
    }
    (void)::vitreo::platform::address_wait_with_timeout(
        m_word, seen, sizeof(*m_word), ::vitreo::platform::kAddressWaitShared,
        OS_CLOCK_MACH_ABSOLUTE_TIME, max_ns);
}

void SharedSyncObject::wake_shared(ControlBlock* c) noexcept {
    c->wake_gen.fetch_add(1, std::memory_order_acq_rel);
    (void)::vitreo::platform::address_wake_all(&c->wake_gen, sizeof(c->wake_gen),
                                      ::vitreo::platform::kAddressWakeShared);
    // Pairs with the fence in add_waiter: either this scan sees the entry,
    // or that waiter's re-probe sees the state change made before this call.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    for (auto& slot : c->waiters) {
        const std::uint64_t entry = slot.load(std::memory_order_relaxed);
        if (entry == 0) continue;
        if (!wake_slot(static_cast<std::uint32_t>(entry >> 32),
                       static_cast<std::uint32_t>(entry))) {
            std::uint64_t expected = entry;
            (void)slot.compare_exchange_strong(expected, 0,
                                               std::memory_order_acq_rel);
        }
    }
}

SharedSyncObject::ControlBlock* SharedSyncObject::cb() noexcept {
    static_assert(sizeof(ControlBlock) <= kBlockBytes);
    return static_cast<ControlBlock*>(m_map);
}

const SharedSyncObject::ControlBlock* SharedSyncObject::cb() const noexcept {
    return static_cast<const ControlBlock*>(m_map);
}

std::shared_ptr<SharedSyncObject> SharedSyncObject::create_or_open(
    const std::string& win_name, SyncKind kind,
    std::int32_t a, std::int32_t b, bool create) {
    // Distinct host namespace from file-mappings to avoid name collisions.
    std::string keyed = "ntsync:" + win_name;
    auto shm = SharedMemory::create_or_open(keyed, kBlockBytes, create);
    if (!shm) return nullptr;

    auto obj = std::shared_ptr<SharedSyncObject>(new SharedSyncObject());
    obj->m_shm = shm;
    obj->m_map_len = kBlockBytes;
    obj->m_map = shm->map_view(0, kBlockBytes);
    if (obj->m_map == nullptr) return nullptr;
    obj->m_name = win_name;
    obj->m_kind = kind;
    obj->m_was_created = shm->is_creator();

    ControlBlock* c = obj->cb();
    if (shm->is_creator()) {
        // Fresh shm is zero-filled. Populate then publish via magic.
        c->kind = static_cast<std::uint32_t>(kind);
        c->owner_pid.store(0, std::memory_order_relaxed);
        c->owner_tid.store(0, std::memory_order_relaxed);
        c->recursion.store(0, std::memory_order_relaxed);
        c->abandoned.store(0, std::memory_order_relaxed);
        switch (kind) {
            case SyncKind::Event:
                c->manual_reset = (a != 0) ? 1u : 0u;
                c->state.store(b != 0 ? 1 : 0, std::memory_order_relaxed);
                break;
            case SyncKind::Mutex:
                c->state.store(a != 0 ? 1 : 0, std::memory_order_relaxed);
                if (a != 0) {
                    c->owner_pid.store(
                        static_cast<std::uint32_t>(::getpid()),
                        std::memory_order_relaxed);
                    c->owner_tid.store(static_cast<std::uint32_t>(b), std::memory_order_relaxed);
                    c->recursion.store(1, std::memory_order_relaxed);
                }
                break;
            case SyncKind::Semaphore:
                c->sem_max = b;
                c->state.store(a, std::memory_order_relaxed);
                break;
        }
        c->magic.store(kMagic, std::memory_order_release);
    } else {
        // Wait (bounded) for the creator to finish initialization.
        for (int i = 0; i < 100000; ++i) {
            if (c->magic.load(std::memory_order_acquire) == kMagic) break;
            std::this_thread::yield();
        }
        obj->m_kind = static_cast<SyncKind>(c->kind);
    }
    if (obj->m_kind == SyncKind::Mutex) {
        OpenMutexes& open = open_mutexes();
        const std::lock_guard lock(open.mu);
        open.objects.push_back(obj.get());
    }
    return obj;
}

SharedSyncObject::~SharedSyncObject() {
    if (m_kind == SyncKind::Mutex) {
        OpenMutexes& open = open_mutexes();
        const std::lock_guard lock(open.mu);
        std::erase(open.objects, this);
    }
    if (m_map != nullptr) {
        SharedMemory::unmap_view(m_map, m_map_len);
    }
}

void SharedSyncObject::release_handle_reference() {
    // Apple mmap(2): closing the descriptor does not unmap pages. The Windows
    // event oracle likewise separates last-handle name unlink from IRP refs.
    m_shm.reset();
}

bool SharedSyncObject::set_event() {
    const bool previous = cb()->state.exchange(1, std::memory_order_acq_rel) != 0;
    wake_shared(cb());
    return previous;
}

bool SharedSyncObject::event_is_signaled() const {
    return cb()->state.load(std::memory_order_acquire) != 0;
}

bool SharedSyncObject::event_manual_reset() const {
    return cb()->manual_reset != 0;
}

bool SharedSyncObject::reset_event() {
    return cb()->state.exchange(0, std::memory_order_acq_rel) != 0;
}

bool SharedSyncObject::thread_owns_mutex(std::uint32_t tid) {
    const auto self = static_cast<std::uint32_t>(::getpid());
    OpenMutexes& open = open_mutexes();
    const std::lock_guard lock(open.mu);
    return std::any_of(open.objects.begin(), open.objects.end(), [&](const SharedSyncObject* mutex) {
        const ControlBlock* c = mutex->cb();
        return c->owner_tid.load(std::memory_order_relaxed) == tid &&
               c->owner_pid.load(std::memory_order_relaxed) == self;
    });
}

bool SharedSyncObject::release_mutex(std::uint32_t tid, std::int32_t* previous_count) {
    ControlBlock* c = cb();
    if (c->owner_pid.load(std::memory_order_acquire) !=
            static_cast<std::uint32_t>(::getpid()) ||
        c->owner_tid.load(std::memory_order_acquire) != tid) {
        return false;
    }
    std::uint32_t r = c->recursion.load(std::memory_order_relaxed);
    if (previous_count) *previous_count = 1 - static_cast<std::int32_t>(r);
    if (r > 1) {
        c->recursion.store(r - 1, std::memory_order_relaxed);
        return true;
    }
    std::int32_t expected = 1;
    if (!c->state.compare_exchange_strong(expected, 2,
                                           std::memory_order_acq_rel)) {
        return false;
    }
    c->recursion.store(0, std::memory_order_relaxed);
    c->owner_tid.store(0, std::memory_order_relaxed);
    c->owner_pid.store(0, std::memory_order_relaxed);
    c->state.store(0, std::memory_order_release);
    wake_shared(c);
    return true;
}

bool SharedSyncObject::abandon_mutex(std::uint32_t tid) {
    if (m_kind != SyncKind::Mutex) return false;
    ControlBlock* c = cb();
    if (c->owner_pid.load(std::memory_order_acquire) !=
            static_cast<std::uint32_t>(::getpid()) ||
        c->owner_tid.load(std::memory_order_acquire) != tid) {
        return false;
    }
    std::int32_t expected = 1;
    if (!c->state.compare_exchange_strong(expected, 2,
                                           std::memory_order_acq_rel)) {
        return false;
    }
    c->recursion.store(0, std::memory_order_relaxed);
    c->owner_tid.store(0, std::memory_order_relaxed);
    c->owner_pid.store(0, std::memory_order_relaxed);
    c->abandoned.store(1, std::memory_order_release);
    c->state.store(0, std::memory_order_release);
    wake_shared(c);
    return true;
}

bool SharedSyncObject::release_semaphore(std::int32_t count, std::int32_t* previous_out) {
    ControlBlock* c = cb();
    std::int32_t prev = c->state.load(std::memory_order_acquire);
    for (;;) {
        std::int32_t next = prev + count;
        if (c->sem_max > 0 && next > c->sem_max) return false;
        if (c->state.compare_exchange_weak(prev, next, std::memory_order_acq_rel)) {
            if (previous_out) *previous_out = prev;
            wake_shared(c);
            return true;
        }
    }
}

bool SharedSyncObject::query_semaphore(std::int32_t* current_out,
                                       std::int32_t* maximum_out) const {
    if (m_kind != SyncKind::Semaphore || m_map == nullptr) {
        return false;
    }
    const ControlBlock* c = static_cast<const ControlBlock*>(m_map);
    if (current_out) {
        *current_out = c->state.load(std::memory_order_acquire);
    }
    if (maximum_out) {
        *maximum_out = c->sem_max;
    }
    return true;
}

SyncConsumeResult SharedSyncObject::try_consume(std::uint32_t tid) {
    ControlBlock* c = cb();

    switch (m_kind) {
        case SyncKind::Event:
            if (c->manual_reset) {
                return c->state.load(std::memory_order_acquire) == 1
                    ? SyncConsumeResult::Acquired
                    : SyncConsumeResult::NotReady;
            } else {
                std::int32_t expected = 1;
                return c->state.compare_exchange_strong(
                           expected, 0, std::memory_order_acq_rel)
                    ? SyncConsumeResult::Acquired
                    : SyncConsumeResult::NotReady;
            }
        case SyncKind::Mutex: {
            // Recursive acquisition by the same tid.
            if (c->owner_pid.load(std::memory_order_acquire) ==
                    static_cast<std::uint32_t>(::getpid()) &&
                c->owner_tid.load(std::memory_order_acquire) == tid &&
                c->state.load(std::memory_order_acquire) == 1) {
                c->recursion.fetch_add(1, std::memory_order_relaxed);
                return SyncConsumeResult::Acquired;
            }
            std::int32_t expected = 0;
            if (c->state.compare_exchange_strong(expected, 2,
                                                 std::memory_order_acq_rel)) {
                c->owner_pid.store(
                    static_cast<std::uint32_t>(::getpid()),
                    std::memory_order_relaxed);
                c->owner_tid.store(tid, std::memory_order_relaxed);
                c->recursion.store(1, std::memory_order_relaxed);
                const bool was_abandoned =
                    c->abandoned.exchange(0, std::memory_order_acq_rel) != 0;
                c->state.store(1, std::memory_order_release);
                return was_abandoned ? SyncConsumeResult::Abandoned
                                     : SyncConsumeResult::Acquired;
            }

            // A host process can disappear without running guest thread-exit
            // cleanup. Claim its held mutex through the transition state so
            // exactly one contender becomes the new owner.
            if (expected == 1) {
                const std::uint32_t dead_pid =
                    c->owner_pid.load(std::memory_order_acquire);
                if (!process_is_live(dead_pid)) {
                    expected = 1;
                    if (c->state.compare_exchange_strong(
                            expected, 2, std::memory_order_acq_rel)) {
                        c->owner_pid.store(
                            static_cast<std::uint32_t>(::getpid()),
                            std::memory_order_relaxed);
                        c->owner_tid.store(tid, std::memory_order_relaxed);
                        c->recursion.store(1, std::memory_order_relaxed);
                        c->abandoned.store(0, std::memory_order_relaxed);
                        c->state.store(1, std::memory_order_release);
                        return SyncConsumeResult::Abandoned;
                    }
                }
            }
            return SyncConsumeResult::NotReady;
        }
        case SyncKind::Semaphore: {
            std::int32_t cur = c->state.load(std::memory_order_acquire);
            while (cur > 0) {
                if (c->state.compare_exchange_weak(cur, cur - 1,
                                                   std::memory_order_acq_rel)) {
                    return SyncConsumeResult::Acquired;
                }
            }
            return SyncConsumeResult::NotReady;
        }
    }
    return SyncConsumeResult::NotReady;
}

void SharedSyncObject::undo_consume(std::uint32_t tid, bool was_abandoned) {
    struct WakeOnExit {
        ControlBlock* c;
        ~WakeOnExit() { wake_shared(c); }
    } wake_on_exit{cb()};
    ControlBlock* c = cb();
    switch (m_kind) {
        case SyncKind::Event:
            if (!c->manual_reset) c->state.store(1, std::memory_order_release);
            break;
        case SyncKind::Mutex:
            if (release_mutex(tid) && was_abandoned) {
                c->abandoned.store(1, std::memory_order_release);
            }
            break;
        case SyncKind::Semaphore:
            c->state.fetch_add(1, std::memory_order_acq_rel);
            break;
    }
}

std::uint32_t SharedSyncObject::wake_generation() const noexcept {
    return cb()->wake_gen.load(std::memory_order_acquire);
}

void SharedSyncObject::park_until_changed(std::uint32_t seen,
                                          std::uint64_t max_ns) noexcept {
    ControlBlock* c = cb();
    const diagnostics::wait_trace::Reason why(
        diagnostics::wait_trace::Kind::SharedObject, trace_key());
    (void)::vitreo::platform::address_wait_with_timeout(
        &c->wake_gen, seen, sizeof(c->wake_gen),
        ::vitreo::platform::kAddressWaitShared, OS_CLOCK_MACH_ABSOLUTE_TIME, max_ns);
}

std::uint64_t SharedSyncObject::trace_key() const noexcept {
    const std::uint64_t key = reinterpret_cast<std::uintptr_t>(m_map);
    if (diagnostics::wait_trace::on()) [[unlikely]] diagnostics::wait_trace::name(key, m_name);
    return key;
}

bool SharedSyncObject::would_satisfy(std::uint32_t tid) const {
    const ControlBlock* c = cb();
    const std::int32_t state = c->state.load(std::memory_order_acquire);
    switch (m_kind) {
        case SyncKind::Event:
            return state == 1;
        case SyncKind::Semaphore:
            return state > 0;
        case SyncKind::Mutex: {
            if (state == 0) return true;
            if (state != 1) return false;
            const std::uint32_t owner =
                c->owner_pid.load(std::memory_order_acquire);
            if (owner == self_pid()) {
                return c->owner_tid.load(std::memory_order_acquire) == tid;
            }
            return !process_is_live(owner);
        }
    }
    return false;
}

bool SharedSyncObject::held_by_other_process() const noexcept {
    if (m_kind != SyncKind::Mutex) return false;
    const ControlBlock* c = cb();
    const std::uint32_t owner = c->owner_pid.load(std::memory_order_acquire);
    return c->state.load(std::memory_order_acquire) != 0 && owner != 0 &&
           owner != self_pid();
}

int SharedSyncObject::add_waiter(std::uint32_t wake_offset) noexcept {
    ControlBlock* c = cb();
    const std::uint64_t entry = waiter_entry(self_pid(), wake_offset);
    for (std::uint32_t i = 0; i < kWaiterSlots; ++i) {
        std::uint64_t expected = 0;
        if (c->waiters[i].compare_exchange_strong(expected, entry,
                                                  std::memory_order_seq_cst)) {
            // Pairs with the fence in wake_shared (store-buffering): the
            // caller's next probe of the state is ordered after this entry.
            std::atomic_thread_fence(std::memory_order_seq_cst);
            return static_cast<int>(i);
        }
    }
    return -1;
}

void SharedSyncObject::remove_waiter(int index,
                                     std::uint32_t wake_offset) noexcept {
    if (index < 0 || static_cast<std::uint32_t>(index) >= kWaiterSlots) return;
    std::uint64_t expected = waiter_entry(self_pid(), wake_offset);
    (void)cb()->waiters[index].compare_exchange_strong(
        expected, 0, std::memory_order_acq_rel);
}

std::uint32_t wait_set(SharedSyncObject** objs, std::uint32_t count,
                       bool wait_all, std::uint32_t timeout_ms,
                       std::uint32_t tid,
                       const std::atomic<bool>* cancel_requested,
                       std::uint64_t* blocked_ns,
                       const std::atomic<bool>* shutdown_requested) {
    using namespace std::chrono;
    if (count == 0 || objs == nullptr) return ntsync::WAIT_FAILED;

    const bool infinite = (timeout_ms == ntsync::INFINITE_TIMEOUT);
    const auto deadline = steady_clock::now() + milliseconds(infinite ? 0 : timeout_ms);

    std::uint32_t backoff_us = 1;
    std::vector<std::pair<std::uint32_t, bool>> acquired;
    for (;;) {
        // Snapshot before probing: a signal after this bumps the generation
        // and the park below returns immediately.
        const std::uint32_t gen_seen =
            (count == 1 && objs[0] != nullptr) ? objs[0]->wake_generation() : 0;
        if ((cancel_requested != nullptr &&
             cancel_requested->load(std::memory_order_acquire)) ||
            (shutdown_requested != nullptr &&
             shutdown_requested->load(std::memory_order_acquire))) {
            return ntsync::WAIT_FAILED;
        }

        if (!wait_all) {
            for (std::uint32_t i = 0; i < count; ++i) {
                if (!objs[i]) continue;
                const SyncConsumeResult result = objs[i]->try_consume(tid);
                if (result != SyncConsumeResult::NotReady) {
                    return (result == SyncConsumeResult::Abandoned
                                ? ntsync::WAIT_ABANDONED_0
                                : ntsync::WAIT_OBJECT_0) + i;
                }
            }
        } else {
            acquired.clear();
            bool all = true;
            for (std::uint32_t i = 0; i < count; ++i) {
                const SyncConsumeResult result = objs[i]
                    ? objs[i]->try_consume(tid)
                    : SyncConsumeResult::NotReady;
                if (result != SyncConsumeResult::NotReady) {
                    acquired.emplace_back(
                        i, result == SyncConsumeResult::Abandoned);
                } else {
                    all = false;
                    break;
                }
            }
            if (all) {
                // handles_waits_probe wfmo_all_abandoned_*: wait-all reports
                // WAIT_ABANDONED_0 itself, never + the mutex's index.
                for (const auto& [idx, was_abandoned] : acquired) {
                    if (was_abandoned) return ntsync::WAIT_ABANDONED_0;
                }
                return ntsync::WAIT_OBJECT_0;
            }
            for (const auto& [idx, was_abandoned] : acquired) {
                objs[idx]->undo_consume(tid, was_abandoned);
            }
        }

        if (timeout_ms == 0) return ntsync::WAIT_TIMEOUT;
        if (!infinite && steady_clock::now() >= deadline) return ntsync::WAIT_TIMEOUT;

        const auto blocked_at = blocked_ns != nullptr
            ? steady_clock::now()
            : steady_clock::time_point{};
        if (count == 1 && objs[0] != nullptr) {
            // Park on the object's wake word until a peer bumps it. The
            // generation was read before the consume attempt above, so a
            // signal landing in between makes the kernel return at once.
            // Bounded so cancellation and shutdown are still observed.
            std::uint64_t park_ns = 50'000'000;
            if (!infinite) {
                const auto left = duration_cast<nanoseconds>(
                    deadline - steady_clock::now()).count();
                if (left <= 0) return ntsync::WAIT_TIMEOUT;
                if (static_cast<std::uint64_t>(left) < park_ns) {
                    park_ns = static_cast<std::uint64_t>(left);
                }
            }
            objs[0]->park_until_changed(gen_seen, park_ns);
            if (blocked_ns != nullptr) {
                *blocked_ns += static_cast<std::uint64_t>(
                    duration_cast<nanoseconds>(steady_clock::now() - blocked_at)
                        .count());
            }
            continue;
        }
        std::this_thread::sleep_for(microseconds(backoff_us));
        if (blocked_ns != nullptr) {
            *blocked_ns += static_cast<std::uint64_t>(
                duration_cast<nanoseconds>(steady_clock::now() - blocked_at)
                    .count());
        }
        if (backoff_us < 2000) backoff_us *= 2;  // cap ~2ms
    }
}

} // namespace vitreo::ipc
