// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_work_queues.hpp
/// @brief Media Foundation work queues: platform queues, private, serial and
/// shared (MMCSS class) queues, scheduled, waiting and periodic items.
///
/// Contract sources: Learn "Using Work Queues" (callbacks serialised within
/// a queue; scheduled items take a negative millisecond time-out and run on
/// the timer queue; periodic callbacks every MFGetTimerPeriodicity),
/// "Work Queue and Threading Improvements" (the multithreaded queue does not
/// serialise; standard queues are serial queues over it; serial queues over
/// any queue; shared queues per MMCSS task; the wait queue), "Multimedia
/// Class Scheduler Service" (default task names), MFPutWorkItem*,
/// MFScheduleWorkItem*, MFPutWaitingWorkItem, MFCancelWorkItem,
/// MFAddPeriodicCallback, MFRemovePeriodicCallback, MFAllocate*WorkQueue*,
/// MFLock/UnlockWorkQueue, MFLockSharedWorkQueue, the MMCSS functions; SDK
/// mfobjects.h queue ids and MFASYNC_* flags; recordings mf_core_probe
/// "Work queues" and mf_platform_probe "Work queue ids".
///
/// Threads: every callback runs on a guest worker thread started through
/// MfPlatServices::start_guest_thread with the Vitreo_MfWorkQueue_Worker
/// thunk and initialised MTA; a host thread only keeps time (scheduled and
/// periodic items) and hands work to a guest worker.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_async.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline mfplat {

using MfWorkKey = u64;

class MfWorkQueues {
public:
    /// SDK mfobjects.h platform queue ids.
    static constexpr u32 kStandard = 1, kRt = 2, kIo = 3, kTimer = 4, kMultithreaded = 5,
                         kLongFunction = 7, kPrivateMask = 0xFFFF0000u, kAll = 0xFFFFFFFFu;
    /// MFASYNC_WORKQUEUE_TYPE (mfapi.h).
    static constexpr u32 kTypeStandard = 0, kTypeWindow = 1, kTypeMultithreaded = 2;

    MfWorkQueues(MfRuntime& rt, MfAsync& async);
    ~MfWorkQueues();
    MfWorkQueues(const MfWorkQueues&) = delete;
    MfWorkQueues& operator=(const MfWorkQueues&) = delete;

    /// Guest address of the Vitreo_MfWorkQueue_Worker thunk (resolved by the
    /// manager when the first worker is needed).
    void set_worker_entry(std::function<GuestAddr()> entry) { m_entry = std::move(entry); }

    // ---- queues --------------------------------------------------------------
    [[nodiscard]] u32 allocate(Marshaler& m, u32 type, GuestAddr out);
    [[nodiscard]] u32 allocate_serial(Marshaler& m, u32 parent, GuestAddr out);
    [[nodiscard]] u32 lock(u32 id);
    [[nodiscard]] u32 unlock(u32 id);
    /// MFLockSharedWorkQueue(wszClass, BasePriority, pdwTaskId, pID).
    [[nodiscard]] u32 lock_shared(Marshaler& m, GuestAddr cls, i32 base_priority, GuestAddr task, GuestAddr out);

    // ---- items -----------------------------------------------------------------
    /// MFPutWorkItem / MFPutWorkItem2: a result made here with @p callback
    /// and @p state.
    [[nodiscard]] u32 put(Marshaler& m, u32 queue, i32 priority, GuestAddr callback, GuestAddr state);
    /// MFPutWorkItemEx / Ex2 / MFInvokeCallback: invokes the result's
    /// MFASYNCRESULT::pCallback with that result.
    [[nodiscard]] u32 put_result(Marshaler& m, u32 queue, i32 priority, GuestAddr result);
    /// MFScheduleWorkItemEx: |timeout| ms when negative, at once otherwise
    /// (recorded +300 fired within 150 ms). @p key_out may be 0.
    [[nodiscard]] u32 schedule(Marshaler& m, GuestAddr result, i64 timeout_ms, GuestAddr key_out);
    /// MFScheduleWorkItem: a result made here.
    [[nodiscard]] u32 schedule_callback(Marshaler& m, GuestAddr callback, GuestAddr state, i64 timeout_ms,
                                        GuestAddr key_out);
    /// Platform work (byte-stream I/O, asynchronous file creation) run on a
    /// guest worker of @p queue, which then reports through a result as the
    /// platform's own operations do (Learn: asynchronous byte-stream I/O
    /// completes on MFASYNC_CALLBACK_QUEUE_IO).
    [[nodiscard]] u32 put_host(Marshaler& m, u32 queue, std::function<void(Marshaler&)> work);
    /// MFPutWaitingWorkItem(hEvent, Priority, pResult, pKey).
    [[nodiscard]] u32 put_waiting(Marshaler& m, u64 event, i32 priority, GuestAddr result, GuestAddr key_out);
    /// MFCancelWorkItem(Key).
    [[nodiscard]] u32 cancel(Marshaler& m, MfWorkKey key);
    /// MFAddPeriodicCallback(Callback, pContext, pdwKey).
    [[nodiscard]] u32 add_periodic(Marshaler& m, GuestAddr fn, GuestAddr context, GuestAddr key_out);
    [[nodiscard]] u32 remove_periodic(Marshaler& m, u32 key);
    [[nodiscard]] static u32 timer_periodicity_ms() { return 10; }  // recorded

    // ---- MMCSS (bookkeeping; the worker maps the class to a host QoS) --------------
    [[nodiscard]] u32 begin_register_mmcss(Marshaler& m, u32 id, GuestAddr cls, u32 task, i32 priority,
                                           GuestAddr cb, GuestAddr state);
    [[nodiscard]] u32 end_register_mmcss(Marshaler& m, GuestAddr result, GuestAddr task_out);
    [[nodiscard]] u32 begin_unregister_mmcss(Marshaler& m, u32 id, GuestAddr cb, GuestAddr state);
    [[nodiscard]] u32 end_unregister_mmcss(Marshaler& m, GuestAddr result);
    [[nodiscard]] u32 mmcss_class(Marshaler& m, u32 id, GuestAddr buf, GuestAddr len);
    [[nodiscard]] u32 mmcss_task_id(Marshaler& m, u32 id, GuestAddr out);
    [[nodiscard]] u32 mmcss_priority(Marshaler& m, u32 id, GuestAddr out);
    [[nodiscard]] u32 register_platform_mmcss(Marshaler& m, GuestAddr cls, GuestAddr task, i32 priority);
    [[nodiscard]] u32 unregister_platform_mmcss();
    /// Queue an Invoke of @p result (one reference handed to the queue).
    [[nodiscard]] u32 put_owned(Marshaler& m, u32 queue, i32 priority, GuestAddr result);

    /// Body of Vitreo_MfWorkQueue_Worker(param): MTA, then run the items of
    /// worker @p param's queue until the queue is gone; returns 0.
    [[nodiscard]] u32 worker_main(Marshaler& m, u32 param);
    /// Process teardown: stop the timer, wake every worker and wait (bounded)
    /// until each has left worker_main (a worker calling it does not wait for
    /// itself). Production calls it from the process exit wake and from
    /// RuntimeContext teardown.
    void begin_shutdown();

    /// Tests: workers currently inside worker_main / started in all.
    [[nodiscard]] usize live_workers() const;
    /// True on a thread that is running worker_main.
    [[nodiscard]] static bool on_worker_thread();

private:
    /// Window: MF_WINDOW_WORKQUEUE, a serial queue whose worker pumps its
    /// guest message queue while idle (Learn MFAllocateWorkQueueEx).
    enum class Kind { Serial, Concurrent, Wait, Window };
    struct Item {
        enum class What { Invoke, Periodic, Host } what{What::Invoke};
        std::function<void(Marshaler&)> host;  ///< What::Host: platform work run on the worker
        GuestAddr result{0};
        i32 priority{0};
        u64 seq{0};
        u32 periodic_key{0};
    };
    struct Queue {
        u32 id{0};
        Kind kind{Kind::Serial};
        u32 max_workers{1};
        std::deque<Item> items;
        u32 refs{1};
        bool platform{false};
        bool freed{false};
        u32 workers{0};
        u32 idle{0};
        u32 running{0};
        std::u16string mmcss_class;
        u32 mmcss_task{0};
        i32 mmcss_priority{0};
        u64 wake{0};  ///< Window queues: the guest event that ends the message wait
    };
    struct Timed {
        std::chrono::steady_clock::time_point due;
        GuestAddr result{0};
    };
    struct Waiting {
        u64 event{0};
        GuestAddr result{0};
        i32 priority{0};
    };
    struct Periodic {
        GuestAddr fn{0};
        GuestAddr context{0};
        bool queued{false};
        bool running{false};
        std::thread::id runner;
    };

    [[nodiscard]] std::shared_ptr<Queue> resolve_locked(u32 id);
    [[nodiscard]] std::shared_ptr<Queue> platform_locked(u32 id);
    [[nodiscard]] u32 enqueue_locked(Marshaler& m, const std::shared_ptr<Queue>& q, Item item,
                                     std::unique_lock<std::mutex>& lock);
    void timer_main();
    void ensure_timer_locked();
    void run_item(Marshaler& m, const Item& item);
    void wait_main(Marshaler& m, const std::shared_ptr<Queue>& q);
    void window_main(Marshaler& m, const std::shared_ptr<Queue>& q);
    /// Dispatch a waiting item whose wait ended, with @p status.
    void fire_waiting(Marshaler& m, MfWorkKey key, u32 status);
    void wake_waits_locked();
    [[nodiscard]] u32 new_allocated_locked(Kind kind, u32 max_workers);
    [[nodiscard]] static bool known_mmcss_class(const std::u16string& cls);
    [[nodiscard]] static std::u16string read_wstr(Marshaler& m, GuestAddr p);

    MfRuntime& m_rt;
    MfAsync& m_async;
    std::function<GuestAddr()> m_entry;
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::unordered_map<u32, std::shared_ptr<Queue>> m_queues;  // platform ids and allocated ids
    std::map<std::u16string, u32> m_shared;                     // MMCSS class (folded) -> queue id
    std::vector<std::shared_ptr<Queue>> m_worker_queue;         // worker param -> its queue
    u32 m_next_index{1};
    u64 m_seq{0};
    u64 m_next_key{1};
    std::map<MfWorkKey, Timed> m_timed;
    std::map<MfWorkKey, Waiting> m_waiting;
    std::map<u32, Periodic> m_periodic;
    u32 m_next_periodic{1};
    std::shared_ptr<Queue> m_wait_queue;
    u64 m_wait_wake{0};      ///< the wait thread's wake event (0 until it runs)
    usize m_wait_rotate{0};  ///< first waiting item of the next wait when > 63 wait
    bool m_platform_mmcss{false};
    std::u16string m_platform_class;
    u32 m_platform_task{0};
    bool m_stopping{false};
    std::thread m_timer;
    bool m_timer_started{false};
    u32 m_live_workers{0};
};

} // namespace vitreo::winapi::mfplat
