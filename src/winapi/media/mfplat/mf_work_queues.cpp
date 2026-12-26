// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_work_queues.hpp"
#include "vitreo/case_fold.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>

#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

namespace vitreo::winapi::inline mfplat {

namespace {

constexpr u32 MF_E_OPERATION_CANCELLED_HR = 0xC00D36EDu;  // mferror.h
constexpr u32 S_OK_HR = 0;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_FAIL_HR = 0x80004005u;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 MF_E_INVALID_WORKQUEUE_HR = 0xC00D36FFu;
constexpr u32 MF_E_NOT_FOUND_HR = 0xC00D36D5u;
constexpr u32 MF_E_BUFFERTOOSMALL_HR = 0xC00D36B1u;
constexpr u32 MF_E_NOT_INITIALIZED_HR = 0xC00D36B6u;
constexpr u32 MF_E_SHUTDOWN_HR = 0xC00D3E85u;
constexpr u32 ERROR_INVALID_TASK_NAME_HR = 0x8007060Eu;  // HRESULT_FROM_WIN32(1550)

// IMFAsyncCallback slots (mfobjects.h).
constexpr u32 kGetParameters = 3;
constexpr u32 kInvoke = 4;

thread_local bool t_on_worker = false;

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

[[nodiscard]] u32 concurrent_workers() {
    const u32 hw = std::max(1u, std::thread::hardware_concurrency());
    return std::min(hw, 8u);
}

void unimplemented_once(std::atomic<bool>& flag, const char* what) {
    if (flag.exchange(true)) return;
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mfplat!work queues: %s\n", what);
}

void apply_qos(const std::u16string& cls) {
#if defined(__APPLE__)
    // MMCSS has no host counterpart; the class picks the nearest QoS tier.
    std::u16string f;
    for (char16_t c : cls) f.push_back(ascii_lower(c));
    qos_class_t q = QOS_CLASS_DEFAULT;
    if (f == u"audio" || f == u"pro audio") q = QOS_CLASS_USER_INTERACTIVE;
    else if (f == u"playback" || f == u"capture") q = QOS_CLASS_USER_INITIATED;
    (void)pthread_set_qos_class_self_np(q, 0);
#else
    (void)cls;
#endif
}

} // namespace

MfWorkQueues::MfWorkQueues(MfRuntime& rt, MfAsync& async) : m_rt(rt), m_async(async) {}

MfWorkQueues::~MfWorkQueues() { begin_shutdown(); }

bool MfWorkQueues::on_worker_thread() { return t_on_worker; }

usize MfWorkQueues::live_workers() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_live_workers;
}

bool MfWorkQueues::known_mmcss_class(const std::u16string& cls) {
    // Learn "Multimedia Class Scheduler Service": the default Tasks.
    static const char16_t* const kTasks[] = {u"audio", u"capture", u"distribution", u"games",
                                             u"playback", u"pro audio", u"window manager"};
    std::u16string f;
    for (char16_t c : cls) f.push_back(ascii_lower(c));
    for (const char16_t* t : kTasks) {
        if (f == t) return true;
    }
    return false;
}

std::u16string MfWorkQueues::read_wstr(Marshaler& m, GuestAddr p) {
    std::u16string s;
    if (p == 0) return s;
    for (u32 i = 0; i < 4096; ++i) {
        auto c = m.read_u16(p + i * 2);
        if (c.is_err() || c.value() == 0) break;
        s.push_back(static_cast<char16_t>(c.value()));
    }
    return s;
}

// ---------------------------------------------------------------------------
// Queues
// ---------------------------------------------------------------------------

std::shared_ptr<MfWorkQueues::Queue> MfWorkQueues::platform_locked(u32 id) {
    // Recorded: every id with a zero high word is accepted (UNDEFINED, 6, 8,
    // 0xFFFF, 0xDEAD fire); the named platform queues are their own serial
    // queues over the multithreaded queue (Learn), everything else is the
    // standard queue.
    u32 key = id;
    if (key != kRt && key != kIo && key != kTimer && key != kMultithreaded && key != kLongFunction) key = kStandard;
    auto it = m_queues.find(key);
    if (it != m_queues.end()) return it->second;
    auto q = std::make_shared<Queue>();
    q->id = key;
    q->platform = true;
    q->kind = key == kMultithreaded ? Kind::Concurrent : Kind::Serial;
    q->max_workers = q->kind == Kind::Concurrent ? concurrent_workers() : 1;
    if (m_platform_mmcss) {
        q->mmcss_class = m_platform_class;
        q->mmcss_task = m_platform_task;
    }
    m_queues[key] = q;
    return q;
}

std::shared_ptr<MfWorkQueues::Queue> MfWorkQueues::resolve_locked(u32 id) {
    if (m_stopping) return nullptr;
    if ((id & kPrivateMask) == 0) return platform_locked(id);
    // Allocated ids are ((2n + 1) << 16) | 1 (recorded bit facts: private-mask
    // bits set, low word non-zero, high bit clear, "allocated ^ 0x10000" is no
    // queue); the low word is not part of the identity ("allocated | 1" fires).
    auto it = m_queues.find(id & kPrivateMask);
    if (it == m_queues.end() || it->second->freed) return nullptr;
    return it->second;
}

u32 MfWorkQueues::new_allocated_locked(Kind kind, u32 max_workers) {
    if (m_next_index >= 0x4000u) return 0;
    const u32 id = (((m_next_index++ << 1) | 1u) << 16) | 1u;
    auto q = std::make_shared<Queue>();
    q->id = id;
    q->kind = kind;
    q->max_workers = max_workers;
    m_queues[id & kPrivateMask] = q;
    return id;
}

u32 MfWorkQueues::allocate(Marshaler& m, u32 type, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;  // recorded "MFAllocateWorkQueue(NULL) -> 80004003"
    Kind kind = Kind::Serial;
    u32 workers = 1;
    if (type == kTypeMultithreaded) {
        kind = Kind::Concurrent;
        workers = concurrent_workers();
    } else if (type != kTypeStandard && type != kTypeWindow) {
        return E_INVALIDARG_HR;
    }
    // Learn MFAllocateWorkQueueEx: MF_WINDOW_WORKQUEUE "has a message loop";
    // its worker waits on its wake event and its message queue at once.
    u64 wake = 0;
    if (type == kTypeWindow) {
        kind = Kind::Window;
        if (!m_rt.services.create_event || !m_rt.services.msg_wait_any || !m_rt.services.pump_messages) {
            return E_OUTOFMEMORY_HR;
        }
        wake = m_rt.services.create_event();
        if (wake == 0) return E_OUTOFMEMORY_HR;
    }
    u32 id = 0;
    bool stopping = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        stopping = m_stopping;
        if (!stopping) {
            id = new_allocated_locked(kind, workers);
            if (id != 0) resolve_locked(id)->wake = wake;
        }
    }
    if (id == 0) {
        if (wake != 0 && m_rt.services.close_handle) m_rt.services.close_handle(wake);
        return stopping ? MF_E_SHUTDOWN_HR : E_OUTOFMEMORY_HR;
    }
    if (m.write_u32(out, id).is_err()) {
        (void)unlock(id);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 MfWorkQueues::allocate_serial(Marshaler& m, u32 parent, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;  // recorded "(STANDARD, NULL) -> 80004003"
    u32 id = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!resolve_locked(parent)) return MF_E_INVALID_WORKQUEUE_HR;  // recorded "(freed)"
        id = new_allocated_locked(Kind::Serial, 1);
    }
    if (id == 0) return E_OUTOFMEMORY_HR;
    if (m.write_u32(out, id).is_err()) {
        (void)unlock(id);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 MfWorkQueues::lock(u32 id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto q = resolve_locked(id);
    if (!q) return MF_E_INVALID_WORKQUEUE_HR;  // recorded "MFLockWorkQueue(freed)"
    if (!q->platform) ++q->refs;               // platform queues: S_OK, no count (recorded)
    return S_OK_HR;
}

u32 MfWorkQueues::unlock(u32 id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto q = resolve_locked(id);
    if (!q) return MF_E_INVALID_WORKQUEUE_HR;  // recorded "MFUnlockWorkQueue 3 unbalanced"
    if (q->platform) return S_OK_HR;
    if (--q->refs == 0) {
        // Freed: no new items; workers run what is queued, then leave.
        q->freed = true;
        m_queues.erase(q->id & kPrivateMask);
        for (auto it = m_shared.begin(); it != m_shared.end();) {
            it = it->second == q->id ? m_shared.erase(it) : std::next(it);
        }
        m_cv.notify_all();
        if (q->wake != 0 && m_rt.services.set_event) m_rt.services.set_event(q->wake);
        // A window queue no worker ever started owns its event alone.
        if (q->wake != 0 && q->workers == 0 && m_rt.services.close_handle) {
            m_rt.services.close_handle(q->wake);
            q->wake = 0;
        }
    }
    return S_OK_HR;
}

void MfWorkQueues::wake_waits_locked() {
    if (m_wait_wake != 0 && m_rt.services.set_event) m_rt.services.set_event(m_wait_wake);
}

u32 MfWorkQueues::lock_shared(Marshaler& m, GuestAddr cls_ptr, i32 base_priority, GuestAddr task, GuestAddr out) {
    if (out == 0 || cls_ptr == 0) return E_POINTER_HR;
    const std::u16string cls = read_wstr(m, cls_ptr);
    // Learn: "" is the regular-priority queue (pdwTaskId NULL, priority 0);
    // any other name must be an MMCSS task (recorded unknown -> E_INVALIDARG).
    // Recorded (mf_m1_addenda_probe "MFLockSharedWorkQueue(\"\", ...)"): the
    // empty class with a task-id pointer or a non-zero priority is
    // E_INVALIDARG with both outputs untouched.
    if (!cls.empty() && !known_mmcss_class(cls)) return E_INVALIDARG_HR;
    if (cls.empty() && (task != 0 || base_priority != 0)) return E_INVALIDARG_HR;
    std::u16string key;
    for (char16_t c : cls) key.push_back(ascii_lower(c));
    u32 id = 0, task_id = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping) return MF_E_SHUTDOWN_HR;
        auto it = m_shared.find(key);
        std::shared_ptr<Queue> q;
        if (it != m_shared.end()) q = resolve_locked(it->second);
        if (!q) {
            id = new_allocated_locked(Kind::Concurrent, concurrent_workers());
            if (id == 0) return E_OUTOFMEMORY_HR;
            q = resolve_locked(id);
            q->mmcss_class = cls;
            q->mmcss_priority = base_priority;
            if (!cls.empty()) q->mmcss_task = static_cast<u32>(m_next_key++);
            m_shared[key] = id;
        } else {
            ++q->refs;  // Learn: the function also locks the queue
        }
        id = q->id;
        task_id = q->mmcss_task;
    }
    if (task != 0 && !cls.empty()) (void)m.write_u32(task, task_id);
    return m.write_u32(out, id).is_ok() ? S_OK_HR : E_POINTER_HR;
}

// ---------------------------------------------------------------------------
// Items
// ---------------------------------------------------------------------------

u32 MfWorkQueues::enqueue_locked(Marshaler& m, const std::shared_ptr<Queue>& q, Item item,
                                 std::unique_lock<std::mutex>& lock) {
    (void)m;
    item.seq = m_seq++;
    // Higher priority first, FIFO among equals (Learn MFPutWorkItem2).
    auto at = q->items.begin();
    while (at != q->items.end() && at->priority >= item.priority) ++at;
    q->items.insert(at, item);
    const bool need_worker = q->idle == 0 && q->workers < q->max_workers;
    u32 param = 0;
    if (need_worker) {
        param = static_cast<u32>(m_worker_queue.size());
        m_worker_queue.push_back(q);
        ++q->workers;
    }
    m_cv.notify_all();
    if (q->kind == Kind::Window && q->wake != 0 && m_rt.services.set_event) m_rt.services.set_event(q->wake);
    if (!need_worker) return S_OK_HR;
    lock.unlock();
    const GuestAddr entry = m_entry ? m_entry() : 0;
    const bool started = entry != 0 && m_rt.services.start_guest_thread &&
                         m_rt.services.start_guest_thread(entry, param);
    lock.lock();
    if (started) return S_OK_HR;
    --q->workers;
    if (q->workers != 0) return S_OK_HR;  // another worker will run it
    // No guest thread can run the item: take it back and fail the put.
    for (auto it = q->items.begin(); it != q->items.end(); ++it) {
        if (it->seq == item.seq) {
            q->items.erase(it);
            break;
        }
    }
    static std::atomic<bool> once{false};
    unimplemented_once(once, "no guest worker thread could be started");
    return E_OUTOFMEMORY_HR;
}

u32 MfWorkQueues::put_owned(Marshaler& m, u32 queue, i32 priority, GuestAddr result) {
    std::unique_lock<std::mutex> lock(m_mutex);
    auto q = resolve_locked(queue);
    if (!q) {
        lock.unlock();
        (void)m_rt.release(m, result);
        return MF_E_INVALID_WORKQUEUE_HR;
    }
    Item item;
    item.result = result;
    item.priority = priority;
    const u32 hr = enqueue_locked(m, q, item, lock);
    if (failed(hr)) {
        lock.unlock();
        (void)m_rt.release(m, result);
    }
    return hr;
}

u32 MfWorkQueues::put_host(Marshaler& m, u32 queue, std::function<void(Marshaler&)> work) {
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_stopping) return MF_E_SHUTDOWN_HR;
    auto q = resolve_locked(queue);
    if (!q) return MF_E_INVALID_WORKQUEUE_HR;
    Item item;
    item.what = Item::What::Host;
    item.host = std::move(work);
    return enqueue_locked(m, q, std::move(item), lock);
}

u32 MfWorkQueues::put(Marshaler& m, u32 queue, i32 priority, GuestAddr callback, GuestAddr state) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!resolve_locked(queue)) return MF_E_INVALID_WORKQUEUE_HR;  // recorded PRIVATE_MASK / ALL
    }
    // Learn: GetParameters is asked for the dispatch flags; recorded: its
    // HRESULT never stops the item (E_FAIL still fires) and the caller's
    // queue is used.
    if (callback != 0) {
        const GuestAddr stage = m_rt.task_alloc(8);
        if (stage != 0) {
            (void)m.write_u64(stage, 0);
            const u64 args[3] = {callback, stage, stage + 4};
            (void)m_rt.call(m, callback, kGetParameters, args, 3);
            m_rt.task_free(stage);
        }
    }
    const GuestAddr result = m_async.new_result(m, 0, callback, state);
    if (result == 0) return E_OUTOFMEMORY_HR;
    return put_owned(m, queue, priority, result);
}

u32 MfWorkQueues::put_result(Marshaler& m, u32 queue, i32 priority, GuestAddr result) {
    if (result == 0) return E_POINTER_HR;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!resolve_locked(queue)) return MF_E_INVALID_WORKQUEUE_HR;  // recorded Ex(PRIVATE_MASK)
    }
    m_rt.add_ref(m, result);
    return put_owned(m, queue, priority, result);
}

void MfWorkQueues::ensure_timer_locked() {
    if (m_timer_started || m_stopping) return;
    m_timer_started = true;
    m_timer = std::thread([this] { timer_main(); });
}

u32 MfWorkQueues::schedule(Marshaler& m, GuestAddr result, i64 timeout_ms, GuestAddr key_out) {
    if (result == 0) return E_POINTER_HR;
    m_rt.add_ref(m, result);
    MfWorkKey key = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_stopping) {
            key = m_next_key++;
            Timed t;
            // Learn: a negative time-out in milliseconds; recorded: zero and
            // positive values fire at once.
            t.due = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeout_ms < 0 ? -timeout_ms : 0);
            t.result = result;
            m_timed[key] = t;
            ensure_timer_locked();
            m_cv.notify_all();
        }
    }
    if (key == 0) {
        (void)m_rt.release(m, result);
        return MF_E_SHUTDOWN_HR;
    }
    if (key_out != 0) (void)m.write_u64(key_out, key);  // MFWORKITEM_KEY is 8 bytes (recorded)
    return S_OK_HR;
}

u32 MfWorkQueues::schedule_callback(Marshaler& m, GuestAddr callback, GuestAddr state, i64 timeout_ms,
                                    GuestAddr key_out) {
    const GuestAddr result = m_async.new_result(m, 0, callback, state);
    if (result == 0) return E_OUTOFMEMORY_HR;
    const u32 hr = schedule(m, result, timeout_ms, key_out);
    (void)m_rt.release(m, result);  // the timer holds its own reference
    return hr;
}

u32 MfWorkQueues::put_waiting(Marshaler& m, u64 event, i32 priority, GuestAddr result, GuestAddr key_out) {
    if (result == 0) return E_POINTER_HR;
    m_rt.add_ref(m, result);
    MfWorkKey key = 0;
    bool start = false;
    u32 param = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping) {
            key = 0;
        } else {
            key = m_next_key++;
            m_waiting[key] = Waiting{event, result, priority};
            // Learn: a single platform wait queue waits on the events.
            if (!m_wait_queue) {
                m_wait_queue = std::make_shared<Queue>();
                m_wait_queue->kind = Kind::Wait;
                m_wait_queue->platform = true;
            }
            if (m_wait_queue->workers == 0) {
                start = true;
                param = static_cast<u32>(m_worker_queue.size());
                m_worker_queue.push_back(m_wait_queue);
                ++m_wait_queue->workers;
            }
            wake_waits_locked();  // the wait thread re-reads its wait set
        }
    }
    if (key == 0) {
        (void)m_rt.release(m, result);
        return MF_E_SHUTDOWN_HR;
    }
    if (start) {
        const GuestAddr entry = m_entry ? m_entry() : 0;
        if (entry == 0 || !m_rt.services.start_guest_thread || !m_rt.services.start_guest_thread(entry, param)) {
            std::lock_guard<std::mutex> lock(m_mutex);
            --m_wait_queue->workers;
            m_waiting.erase(key);
            static std::atomic<bool> once{false};
            unimplemented_once(once, "no guest thread for the wait queue");
            (void)m_rt.release(m, result);
            return E_OUTOFMEMORY_HR;
        }
    }
    if (key_out != 0) (void)m.write_u64(key_out, key);  // pKey may be NULL (Learn, recorded)
    return S_OK_HR;
}

u32 MfWorkQueues::cancel(Marshaler& m, MfWorkKey key) {
    GuestAddr drop = 0, fire = 0;
    i32 priority = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (auto it = m_timed.find(key); it != m_timed.end()) {
            drop = it->second.result;  // recorded: a cancelled scheduled item never runs
            m_timed.erase(it);
        } else if (auto w = m_waiting.find(key); w != m_waiting.end()) {
            // Recorded: cancelling a pending waiting item still invokes its
            // callback (fired=1 right after MFCancelWorkItem).
            fire = w->second.result;
            priority = w->second.priority;
            m_waiting.erase(w);
            wake_waits_locked();
        } else {
            return MF_E_NOT_FOUND_HR;  // recorded: ran, twice, or key 0
        }
    }
    if (drop != 0) (void)m_rt.release(m, drop);
    if (fire != 0) {
        // Recorded (mf_m1_addenda_probe "cancelled waiting item"): invoked
        // at once with MF_E_OPERATION_CANCELLED, never again on the signal.
        (void)m_async.set_status(m, fire, MF_E_OPERATION_CANCELLED_HR);
        (void)put_owned(m, kStandard, priority, fire);
    }
    return S_OK_HR;
}

u32 MfWorkQueues::add_periodic(Marshaler& m, GuestAddr fn, GuestAddr context, GuestAddr key_out) {
    if (fn == 0) return E_POINTER_HR;
    m_rt.add_ref(m, context);  // held while registered
    u32 key = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_stopping) {
            key = m_next_periodic++;
            m_periodic[key] = Periodic{fn, context};
            ensure_timer_locked();
            m_cv.notify_all();
        }
    }
    if (key == 0) {
        (void)m_rt.release(m, context);
        return MF_E_SHUTDOWN_HR;
    }
    if (key_out != 0) (void)m.write_u32(key_out, key);
    return S_OK_HR;
}

u32 MfWorkQueues::remove_periodic(Marshaler& m, u32 key) {
    GuestAddr ctx = 0;
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        auto it = m_periodic.find(key);
        if (it == m_periodic.end()) return MF_E_NOT_FOUND_HR;  // recorded "twice -> c00d36d5"
        // Learn: returns after a running call has finished (unless asked from
        // inside that call).
        m_cv.wait_for(lock, std::chrono::seconds(5), [&] {
            auto p = m_periodic.find(key);
            return p == m_periodic.end() || !p->second.running || p->second.runner == std::this_thread::get_id();
        });
        it = m_periodic.find(key);
        if (it == m_periodic.end()) return MF_E_NOT_FOUND_HR;
        ctx = it->second.context;
        m_periodic.erase(it);
        m_cv.notify_all();
    }
    (void)m_rt.release(m, ctx);
    return S_OK_HR;
}

// ---------------------------------------------------------------------------
// Timer (host: keeps time only) and workers (guest)
// ---------------------------------------------------------------------------

void MfWorkQueues::timer_main() {
    std::unique_lock<std::mutex> lock(m_mutex);
    auto next_tick = std::chrono::steady_clock::now() + std::chrono::milliseconds(timer_periodicity_ms());
    while (!m_stopping) {
        const auto now = std::chrono::steady_clock::now();
        // Due scheduled items go to the timer queue (Learn).
        for (auto it = m_timed.begin(); it != m_timed.end();) {
            if (it->second.due > now) { ++it; continue; }
            auto q = platform_locked(kTimer);
            Item item;
            item.result = it->second.result;
            it = m_timed.erase(it);
            item.seq = m_seq++;
            q->items.push_back(item);
            m_cv.notify_all();
        }
        if (now >= next_tick) {
            next_tick = now + std::chrono::milliseconds(timer_periodicity_ms());
            for (auto& [key, p] : m_periodic) {
                if (p.queued || p.running) continue;
                p.queued = true;
                Item item;
                item.what = Item::What::Periodic;
                item.periodic_key = key;
                item.seq = m_seq++;
                platform_locked(kTimer)->items.push_back(item);
            }
            m_cv.notify_all();
        }
        // A timer-queue item needs a worker; starting one calls the guest
        // thread service, so do it unlocked.
        auto tq = platform_locked(kTimer);
        if (!tq->items.empty() && tq->workers == 0) {
            const u32 param = static_cast<u32>(m_worker_queue.size());
            m_worker_queue.push_back(tq);
            ++tq->workers;
            lock.unlock();
            const GuestAddr entry = m_entry ? m_entry() : 0;
            const bool ok = entry != 0 && m_rt.services.start_guest_thread &&
                            m_rt.services.start_guest_thread(entry, param);
            lock.lock();
            if (!ok) {
                --tq->workers;
                static std::atomic<bool> once{false};
                unimplemented_once(once, "no guest worker for the timer queue");
            }
        }
        auto wake = next_tick;
        for (const auto& [k, t] : m_timed) wake = std::min(wake, t.due);
        if (m_periodic.empty() && m_timed.empty()) {
            m_cv.wait(lock, [&] { return m_stopping || !m_periodic.empty() || !m_timed.empty(); });
            next_tick = std::chrono::steady_clock::now() + std::chrono::milliseconds(timer_periodicity_ms());
        } else {
            m_cv.wait_until(lock, wake);
        }
    }
}

void MfWorkQueues::run_item(Marshaler& m, const Item& item) {
    if (item.what == Item::What::Host) {
        item.host(m);
        return;
    }
    if (item.what == Item::What::Periodic) {
        GuestAddr fn = 0, ctx = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_periodic.find(item.periodic_key);
            if (it == m_periodic.end()) return;
            it->second.queued = false;
            it->second.running = true;
            it->second.runner = std::this_thread::get_id();
            fn = it->second.fn;
            ctx = it->second.context;
        }
        // MFPERIODICCALLBACK: void (IUnknown* pContext).
        const u64 args[1] = {ctx};
        if (m_rt.services.function_call) (void)m_rt.services.function_call(m, fn, args, 1);
        std::lock_guard<std::mutex> lock(m_mutex);
        if (auto it = m_periodic.find(item.periodic_key); it != m_periodic.end()) it->second.running = false;
        m_cv.notify_all();
        return;
    }
    // Learn: the queue calls IMFAsyncCallback::Invoke(pResult) with the
    // callback the result carries (MFASYNCRESULT::pCallback).
    const GuestAddr cb = m_async.callback_of(m, item.result);
    if (cb != 0) {
        const u64 args[2] = {cb, item.result};
        (void)m_rt.call(m, cb, kInvoke, args, 2);
    }
    (void)m_rt.release(m, item.result);
}

void MfWorkQueues::fire_waiting(Marshaler& m, MfWorkKey key, u32 status) {
    Waiting w;
    {
        std::lock_guard<std::mutex> g(m_mutex);
        auto it = m_waiting.find(key);
        if (it == m_waiting.end()) return;  // cancelled meanwhile
        w = it->second;
        m_waiting.erase(it);
    }
    // Recorded (mf_m1_addenda_probe "signalled waiting item"): the result is
    // invoked with the wait's status, S_OK for a signalled event.
    (void)m_async.set_status(m, w.result, status);
    // Learn: dispatched on the queue the callback's GetParameters names
    // (standard by default).
    u32 queue = kStandard;
    const GuestAddr cb = m_async.callback_of(m, w.result);
    if (cb != 0) {
        const GuestAddr stage = m_rt.task_alloc(8);
        if (stage != 0) {
            (void)m.write_u64(stage, 0);
            const u64 args[3] = {cb, stage, stage + 4};
            if (!failed(m_rt.call(m, cb, kGetParameters, args, 3))) {
                const u32 named = m.read_u32(stage + 4).value_or(0);
                if (named != 0) queue = named;
            }
            m_rt.task_free(stage);
        }
    }
    if (failed(put_owned(m, queue, w.priority, w.result))) (void)put_owned(m, kStandard, w.priority, w.result);
}

void MfWorkQueues::wait_main(Marshaler& m, const std::shared_ptr<Queue>& q) {
    (void)q;
    // One blocking WaitForMultipleObjects on every waiting item's event plus
    // the thread's own wake event (Learn MFPutWaitingWorkItem: the platform
    // waits on the handle). put_waiting / cancel / shutdown set the wake
    // event so the wait set is read again.
    constexpr u32 kWaitObject0 = 0, kWaitAbandoned0 = 0x80, kWaitTimeout = 0x102, kWaitFailed = 0xFFFFFFFFu;
    constexpr usize kMaxWait = 63;  // MAXIMUM_WAIT_OBJECTS less the wake event
    constexpr u32 ERROR_INVALID_HANDLE_HR = 0x80070006u;
    const u64 wake = m_rt.services.create_event ? m_rt.services.create_event() : 0;
    std::unique_lock<std::mutex> lock(m_mutex);
    m_wait_wake = wake;
    if (wake == 0 || !m_rt.services.wait_any) {
        static std::atomic<bool> once{false};
        unimplemented_once(once, "no guest wait for the wait queue");
        m_wait_wake = 0;
        return;
    }
    while (!m_stopping) {
        std::vector<MfWorkKey> keys;
        std::vector<u64> handles;
        std::vector<MfWorkKey> armed;
        for (const auto& [key, w] : m_waiting) {
            if (w.event != 0) armed.push_back(key);  // a NULL event never fires (recorded)
        }
        const bool overflow = armed.size() > kMaxWait;
        if (overflow) m_wait_rotate %= armed.size();
        for (usize i = 0; i < armed.size() && keys.size() < kMaxWait; ++i) {
            const MfWorkKey key = armed[(i + (overflow ? m_wait_rotate : 0)) % armed.size()];
            keys.push_back(key);
            handles.push_back(m_waiting[key].event);
        }
        handles.push_back(wake);
        lock.unlock();
        // More than 63 events: wait on a window of them and move it on each
        // short timeout, so every event is waited on in turn.
        const u32 r = m_rt.services.wait_any(m, handles.data(), static_cast<u32>(handles.size()),
                                             overflow ? 16u : 0xFFFFFFFFu);
        const usize n = keys.size();
        if (r >= kWaitObject0 && r < kWaitObject0 + n) {
            fire_waiting(m, keys[r - kWaitObject0], S_OK_HR);
        } else if (r >= kWaitAbandoned0 && r < kWaitAbandoned0 + n) {
            fire_waiting(m, keys[r - kWaitAbandoned0], S_OK_HR);
        } else if (r == kWaitFailed) {
            // A handle that cannot be waited on (closed by its owner): its
            // item ends with the wait's failure, the others wait on.
            for (usize i = 0; i < n; ++i) {
                if (m_rt.services.wait_any(m, &handles[i], 1, 0) == kWaitFailed) {
                    fire_waiting(m, keys[i], ERROR_INVALID_HANDLE_HR);
                }
            }
        } else if (r == kWaitTimeout && overflow) {
            std::lock_guard<std::mutex> g(m_mutex);
            m_wait_rotate += kMaxWait;
        }
        lock.lock();
    }
    m_wait_wake = 0;
    lock.unlock();
    if (m_rt.services.close_handle) m_rt.services.close_handle(wake);
    lock.lock();
}

void MfWorkQueues::window_main(Marshaler& m, const std::shared_ptr<Queue>& q) {
    // MF_WINDOW_WORKQUEUE: run the queue's items one at a time and, while it
    // has none, wait for either a new item (its wake event) or a message for
    // this thread, which is then dispatched (MsgWaitForMultipleObjects loop).
    constexpr u32 kWaitObject0 = 0;
    std::unique_lock<std::mutex> lock(m_mutex);
    for (;;) {
        if (m_stopping) break;
        if (!q->items.empty() && q->running == 0) {
            Item item = q->items.front();
            q->items.pop_front();
            ++q->running;
            lock.unlock();
            run_item(m, item);
            m_rt.services.pump_messages(m);  // what the callback posted
            lock.lock();
            --q->running;
            m_cv.notify_all();
            continue;
        }
        if (q->freed && q->items.empty()) break;
        const u64 wake = q->wake;
        lock.unlock();
        const u32 r = m_rt.services.msg_wait_any(m, &wake, 1, 0xFFFFFFFFu);
        if (r == kWaitObject0 + 1) m_rt.services.pump_messages(m);
        lock.lock();
    }
    --q->workers;
    const u64 wake = q->workers == 0 && q->freed ? q->wake : 0;
    if (wake != 0) q->wake = 0;
    lock.unlock();
    if (wake != 0 && m_rt.services.close_handle) m_rt.services.close_handle(wake);
}

u32 MfWorkQueues::worker_main(Marshaler& m, u32 param) {
    std::shared_ptr<Queue> q;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (param >= m_worker_queue.size()) return 0;
        q = m_worker_queue[param];
        ++m_live_workers;
    }
    t_on_worker = true;
    if (m_rt.services.com_init_mta) (void)m_rt.services.com_init_mta(m);  // recorded APTTYPE_MTA
    if (q->kind == Kind::Wait) {
        wait_main(m, q);
    } else if (q->kind == Kind::Window) {
        window_main(m, q);
    } else {
        std::u16string applied;
        std::unique_lock<std::mutex> lock(m_mutex);
        for (;;) {
            if (q->mmcss_class != applied) {
                applied = q->mmcss_class;
                apply_qos(applied);
            }
            const auto runnable = [&] {
                return !q->items.empty() && (q->kind == Kind::Concurrent || q->running == 0);
            };
            ++q->idle;
            m_cv.wait(lock, [&] { return m_stopping || runnable() || (q->freed && q->items.empty()); });
            --q->idle;
            if (m_stopping || (!runnable() && q->freed && q->items.empty())) break;
            if (!runnable()) continue;
            Item item = q->items.front();
            q->items.pop_front();
            ++q->running;
            lock.unlock();
            run_item(m, item);
            lock.lock();
            --q->running;
            m_cv.notify_all();
        }
        --q->workers;
    }
    if (m_rt.services.com_uninit) m_rt.services.com_uninit(m);
    t_on_worker = false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (q->kind == Kind::Wait) --q->workers;
    --m_live_workers;
    m_cv.notify_all();
    return 0;
}

void MfWorkQueues::begin_shutdown() {
    std::vector<Item> dropped;
    std::vector<GuestAddr> results;
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_stopping && !m_timer.joinable() && m_live_workers <= (t_on_worker ? 1u : 0u)) return;
        m_stopping = true;
        m_cv.notify_all();
        // Guest waits end on their wake events.
        wake_waits_locked();
        if (m_rt.services.set_event) {
            for (auto& [id, q] : m_queues) if (q->wake != 0) m_rt.services.set_event(q->wake);
        }
        // A worker may itself be ending the process (ExitProcess from an
        // Invoke reaches the exit wake): it does not wait for itself.
        const usize self = t_on_worker ? 1u : 0u;
        m_cv.wait_for(lock, std::chrono::seconds(5), [&] { return m_live_workers <= self; });
        for (auto& [id, q] : m_queues) {
            for (const Item& i : q->items) dropped.push_back(i);
            q->items.clear();
        }
        for (auto& [k, t] : m_timed) results.push_back(t.result);
        m_timed.clear();
        for (auto& [k, w] : m_waiting) results.push_back(w.result);
        m_waiting.clear();
    }
    if (m_timer.joinable()) m_timer.join();
    (void)dropped;
    (void)results;  // the process is going away; guest objects are not called back
}

// ---------------------------------------------------------------------------
// MMCSS
// ---------------------------------------------------------------------------

u32 MfWorkQueues::begin_register_mmcss(Marshaler& m, u32 id, GuestAddr cls_ptr, u32 task, i32 priority,
                                       GuestAddr cb, GuestAddr state) {
    const std::u16string cls = read_wstr(m, cls_ptr);
    if (!known_mmcss_class(cls)) return ERROR_INVALID_TASK_NAME_HR;  // recorded 8007060e
    u32 task_id = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto q = resolve_locked(id);
        if (!q) return MF_E_INVALID_WORKQUEUE_HR;
        q->mmcss_class = cls;
        q->mmcss_task = task != 0 ? task : static_cast<u32>(m_next_key++);  // recorded task=nonzero
        q->mmcss_priority = priority;
        task_id = q->mmcss_task;
        m_cv.notify_all();
    }
    // Completion is a work item: the callback's End call reads the task id.
    const GuestAddr result = m_async.new_result(m, 0, cb, state);
    if (result == 0) return E_OUTOFMEMORY_HR;
    if (auto r = m_async.find(result)) r->payload = task_id;
    return put_owned(m, kStandard, 0, result);
}

u32 MfWorkQueues::end_register_mmcss(Marshaler& m, GuestAddr result, GuestAddr task_out) {
    auto r = m_async.find(result);
    if (!r) return E_INVALIDARG_HR;
    if (task_out != 0) (void)m.write_u32(task_out, static_cast<u32>(r->payload.load()));
    return m_async.status_of(m, result);
}

u32 MfWorkQueues::begin_unregister_mmcss(Marshaler& m, u32 id, GuestAddr cb, GuestAddr state) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto q = resolve_locked(id);
        if (!q) return MF_E_INVALID_WORKQUEUE_HR;
        q->mmcss_class.clear();
        q->mmcss_task = 0;
        q->mmcss_priority = 0;
        m_cv.notify_all();
    }
    const GuestAddr result = m_async.new_result(m, 0, cb, state);
    if (result == 0) return E_OUTOFMEMORY_HR;
    return put_owned(m, kStandard, 0, result);
}

u32 MfWorkQueues::end_unregister_mmcss(Marshaler& m, GuestAddr result) {
    if (!m_async.find(result)) return E_INVALIDARG_HR;
    return m_async.status_of(m, result);
}

u32 MfWorkQueues::mmcss_class(Marshaler& m, u32 id, GuestAddr buf, GuestAddr len) {
    if (len == 0) return E_POINTER_HR;
    if (buf == 0) return E_POINTER_HR;  // recorded "(allocated, NULL) length -> 80004003 unchanged"
    std::u16string cls;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto q = resolve_locked(id);
        if (!q) return MF_E_INVALID_WORKQUEUE_HR;
        cls = q->mmcss_class;
    }
    const u32 have = m.read_u32(len).value_or(0);
    const u32 need = static_cast<u32>(cls.size()) + 1;
    if (have < need) {
        (void)m.write_u32(len, need);  // recorded: required length (1 for no class)
        return MF_E_BUFFERTOOSMALL_HR;
    }
    for (u32 i = 0; i < cls.size(); ++i) (void)m.write_u16(buf + i * 2, cls[i]);
    (void)m.write_u16(buf + static_cast<GuestAddr>(cls.size()) * 2, 0);
    return S_OK_HR;  // recorded: the length is left as passed (64)
}

u32 MfWorkQueues::mmcss_task_id(Marshaler& m, u32 id, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;  // recorded
    u32 task = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto q = resolve_locked(id);
        if (!q) return MF_E_INVALID_WORKQUEUE_HR;
        task = q->mmcss_task;
    }
    if (task == 0) return E_FAIL_HR;  // recorded "(STANDARD) -> 80004005 unchanged"
    return m.write_u32(out, task).is_ok() ? S_OK_HR : E_POINTER_HR;
}

u32 MfWorkQueues::mmcss_priority(Marshaler& m, u32 id, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;  // recorded
    i32 p = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto q = resolve_locked(id);
        if (!q) return MF_E_INVALID_WORKQUEUE_HR;
        p = q->mmcss_priority;
    }
    return m.write_u32(out, static_cast<u32>(p)).is_ok() ? S_OK_HR : E_POINTER_HR;
}

u32 MfWorkQueues::register_platform_mmcss(Marshaler& m, GuestAddr cls_ptr, GuestAddr task, i32 priority) {
    const std::u16string cls = read_wstr(m, cls_ptr);
    if (!known_mmcss_class(cls)) return ERROR_INVALID_TASK_NAME_HR;  // recorded
    u32 task_id = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const u32 asked = task != 0 ? m.read_u32(task).value_or(0) : 0u;
        m_platform_mmcss = true;
        m_platform_class = cls;
        m_platform_task = asked != 0 ? asked : static_cast<u32>(m_next_key++);
        task_id = m_platform_task;
        for (auto& [id, q] : m_queues) {
            if (!q->platform) continue;
            q->mmcss_class = cls;
            q->mmcss_task = task_id;
            q->mmcss_priority = priority;
        }
        m_cv.notify_all();
    }
    if (task != 0) (void)m.write_u32(task, task_id);
    return S_OK_HR;
}

u32 MfWorkQueues::unregister_platform_mmcss() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_platform_mmcss) return MF_E_NOT_INITIALIZED_HR;  // recorded "twice -> c00d36b6"
    m_platform_mmcss = false;
    m_platform_class.clear();
    m_platform_task = 0;
    for (auto& [id, q] : m_queues) {
        if (!q->platform) continue;
        q->mmcss_class.clear();
        q->mmcss_task = 0;
        q->mmcss_priority = 0;
    }
    m_cv.notify_all();
    return S_OK_HR;
}

} // namespace vitreo::winapi::mfplat
