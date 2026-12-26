// IMFAsyncResult and the work queues, on guest worker threads (the fixture runs
// each guest thread on a host thread with its own CPU state). Expected values
// replay mf_core_probe{64,32}.expected ("IMFAsyncResult", "Work queues",
// "IMFTrackedSample") and mf_platform_probe{64,32}.expected ("Work queue ids");
// every wait is bounded.
#include "mf_platform_fixture.hpp"
#include "mf_oracle_replay.hpp"
#include "winapi/media/media_iids.hpp"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

constexpr u32 E_ABORT_HR = 0x80004004u;
constexpr u32 MF_E_INVALID_WORKQUEUE_HR = 0xC00D36FFu;

enum : u32 { GetState = 3, GetStatus = 4, SetStatus = 5, GetObject = 6, GetStateNoAddRef = 7 };

struct Cb {
    GuestAddr addr{0};
    std::atomic<int> invoked{0};
    std::atomic<int> not_on_worker{0};
    std::atomic<int> not_mta{0};
    std::atomic<int> in_flight{0};
    std::atomic<int> max_parallel{0};
    std::mutex mu;
    std::vector<GuestAddr> results;
    std::vector<u32> statuses;
    std::vector<int> order;  // hook-defined tags
    u32 params_hr{E_NOTIMPL_HR};
    u32 params_flags{0};
    u32 params_queue{0};
    int sleep_ms{0};
    bool keep{false};  // AddRef each result (an End* call follows), released by the test
    std::function<void(Marshaler&, GuestAddr)> hook;
};

class MfQueuesTest : public MfPlatformFixture {
protected:
    Recording core() const { return Recording::load("mf_core_probe", is64 ? 64 : 32); }
    Recording plat() const { return Recording::load("mf_platform_probe", is64 ? 64 : 32); }

    std::shared_ptr<Cb> make_cb() {
        auto cb = std::make_shared<Cb>();
        cb->addr = make_fake({kIID_IMFAsyncCallback});
        FakeGuestObject& f = fake(cb->addr);
        f.slots[3] = [cb](Marshaler& m, const u64* a, usize) {  // GetParameters
            if (cb->params_hr == S_OK_HR) {
                (void)m.write_u32(static_cast<GuestAddr>(a[1]), cb->params_flags);
                (void)m.write_u32(static_cast<GuestAddr>(a[2]), cb->params_queue);
            }
            return cb->params_hr;
        };
        f.slots[4] = [this, cb](Marshaler& m, const u64* a, usize) {  // Invoke
            const int now = ++cb->in_flight;
            int seen = cb->max_parallel.load();
            while (seen < now && !cb->max_parallel.compare_exchange_weak(seen, now)) {}
            if (!is_guest_worker(std::this_thread::get_id()) || !MfWorkQueues::on_worker_thread()) ++cb->not_on_worker;
            {
                std::lock_guard<std::mutex> lock(fake_mutex);
                if (mta_ids.count(std::this_thread::get_id()) == 0) ++cb->not_mta;
            }
            const GuestAddr r = static_cast<GuestAddr>(a[1]);
            if (cb->keep) (void)mgr.table().add_ref(r);
            {
                std::lock_guard<std::mutex> lock(cb->mu);
                cb->results.push_back(r);
                cb->statuses.push_back(mgr.async().status_of(m, r));
            }
            if (cb->sleep_ms) std::this_thread::sleep_for(std::chrono::milliseconds(cb->sleep_ms));
            if (cb->hook) cb->hook(m, r);
            --cb->in_flight;
            ++cb->invoked;
            return S_OK_HR;
        };
        return cb;
    }
    GuestAddr new_result(GuestAddr obj, const std::shared_ptr<Cb>& cb, GuestAddr state) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.async().create_result(marshaler, obj, cb ? cb->addr : 0, state, out), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    /// "fired=" of a put on @p queue, waited up to @p ms.
    std::string fired(u32 hr, const std::shared_ptr<Cb>& cb, int ms = 2000) {
        const bool f = hr == S_OK_HR ? eventually([&] { return cb->invoked.load() > 0; }, ms)
                                     : (std::this_thread::sleep_for(std::chrono::milliseconds(50)), cb->invoked.load() > 0);
        return f ? "1" : "0";
    }
    u32 alloc_queue(u32 type = MfWorkQueues::kTypeStandard) {
        const GuestAddr o = alloc(4);
        EXPECT_EQ(mgr.queues().allocate(marshaler, type, o), S_OK_HR);
        return rd32(o);
    }
};

TEST_P(MfQueuesTest, AsyncResultMatchesRecording) {
    const Recording r = core();
    auto cb = make_cb();
    GuestAddr res = new_result(0, cb, 0);
    GuestAddr out = out_ptr();
    EXPECT_EQ(hr(MfIface::AsyncResult, res, GetState, {out}), r.row("GetState with NULL state").hr);
    EXPECT_TRUE(untouched_ptr(out));
    EXPECT_EQ(hr(MfIface::AsyncResult, res, GetStatus), r.row("GetStatus default").hr);
    EXPECT_EQ(hr(MfIface::AsyncResult, res, SetStatus, {E_ABORT_HR}), r.row("SetStatus(E_ABORT)").hr);
    EXPECT_EQ(hr(MfIface::AsyncResult, res, GetStatus), r.row("GetStatus after SetStatus").hr);
    out = out_ptr();
    EXPECT_EQ(hr(MfIface::AsyncResult, res, GetObject, {out}), r.row("GetObject with NULL object").hr);
    EXPECT_TRUE(untouched_ptr(out));
    EXPECT_EQ(method(MfIface::AsyncResult, res, GetStateNoAddRef) == 0 ? "null" : "set", r.row("GetStateNoAddRef NULL state").rest);
    EXPECT_EQ(release(MfIface::AsyncResult, res), 0u);

    const GuestAddr state = make_fake(), obj = make_fake();
    res = new_result(obj, cb, state);
    EXPECT_EQ(std::to_string(fake_refs(state)), r.row("state refcount after create").rest);
    const u32 before = fake_refs(state);
    const u64 p = method(MfIface::AsyncResult, res, GetStateNoAddRef);
    EXPECT_EQ("identity=" + std::string(p == state ? "same" : "other") + " refdelta=" +
                  std::to_string(static_cast<int>(fake_refs(state)) - static_cast<int>(before)),
              r.row("GetStateNoAddRef").rest);
    out = out_ptr();
    EXPECT_EQ(hr(MfIface::AsyncResult, res, GetObject, {out}), r.row("GetObject identity").hr);
    EXPECT_EQ(rd_ptr(out) == obj ? "same" : "other", r.row("GetObject identity").rest);
    (void)fake_call(marshaler, obj, 2, std::vector<u64>{obj}.data(), 1);
    out = out_ptr();
    EXPECT_EQ(hr(MfIface::AsyncResult, res, GetState, {out}), r.row("GetState identity").hr);
    EXPECT_EQ(rd_ptr(out) == state ? "same" : "other", r.row("GetState identity").rest);
    (void)fake_call(marshaler, state, 2, std::vector<u64>{state}.data(), 1);
    EXPECT_EQ(r.fact("GetState(NULL): "), "exception c0000005");
    (void)hr(MfIface::AsyncResult, res, GetState, {0});
    EXPECT_TRUE(pending_av());
    clear_pending();
    EXPECT_EQ(r.fact("GetObject(NULL): "), "exception c0000005");
    (void)hr(MfIface::AsyncResult, res, GetObject, {0});
    EXPECT_TRUE(pending_av());
    clear_pending();
    // MFInvokeCallback: Invoke on a worker, MTA, other thread.
    EXPECT_EQ(mgr.queues().put_result(marshaler, MfWorkQueues::kStandard, 0, res), r.row("MFInvokeCallback").hr);
    ASSERT_TRUE(eventually([&] { return cb->invoked.load() == 1; }));
    EXPECT_EQ(cb->not_on_worker.load(), 0);
    EXPECT_EQ(cb->not_mta.load(), 0);
    EXPECT_EQ(r.fact("MFInvokeCallback invoke: "), "invoked=1 thread=different apartment=APTTYPE_MTA");
    (void)release(MfIface::AsyncResult, res);  // the queue released its own reference after Invoke
    EXPECT_TRUE(eventually([&] { return fake_refs(state) == 1u; }));
    EXPECT_EQ(std::to_string(fake_refs(state)), r.row("state refcount after result release").rest);
    EXPECT_EQ(mgr.async().create_result(marshaler, 0, cb->addr, 0, 0), r.row("MFCreateAsyncResult(NULL out)").hr);
    out = out_ptr();
    EXPECT_EQ(mgr.async().create_result(marshaler, 0, 0, 0, out), r.row("MFCreateAsyncResult(no callback)").hr);
    EXPECT_EQ(release(MfIface::AsyncResult, static_cast<GuestAddr>(rd_ptr(out))), 0u);
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; }));
    EXPECT_EQ(mgr.platform_locks(), 0u);  // a result locks the platform while it lives (Learn)
}

TEST_P(MfQueuesTest, GuestLayoutIsMfAsyncResult) {
    auto cb = make_cb();
    const GuestAddr res = new_result(0, cb, 0);
    const MfAsyncLayout L = MfAsyncLayout::of(is64);
    EXPECT_EQ(L.size, is64 ? 64u : 40u);  // sizeof(MFASYNCRESULT), mfapi.h
    EXPECT_EQ(rd_ptr(res + L.callback), cb->addr);
    EXPECT_EQ(rd32(res + L.status), 0u);
    EXPECT_EQ(hr(MfIface::AsyncResult, res, SetStatus, {E_ABORT_HR}), S_OK_HR);
    EXPECT_EQ(rd32(res + L.status), E_ABORT_HR);
    // A guest writing hrStatusResult directly is seen by GetStatus.
    ASSERT_TRUE(memory.write_u32(res + L.status, 0x80000005u).is_ok());
    EXPECT_EQ(hr(MfIface::AsyncResult, res, GetStatus), 0x80000005u);
    EXPECT_EQ(release(MfIface::AsyncResult, res), 0u);
}

TEST_P(MfQueuesTest, StandardQueuesMatchRecording) {
    const Recording r = core();
    const std::pair<const char*, u32> ids[] = {
        {"MFASYNC_CALLBACK_QUEUE_STANDARD", 1}, {"MFASYNC_CALLBACK_QUEUE_RT", 2}, {"MFASYNC_CALLBACK_QUEUE_IO", 3},
        {"MFASYNC_CALLBACK_QUEUE_TIMER", 4}, {"MFASYNC_CALLBACK_QUEUE_MULTITHREADED", 5},
        {"MFASYNC_CALLBACK_QUEUE_LONG_FUNCTION", 7}, {"MFASYNC_CALLBACK_QUEUE_PRIVATE_MASK", 0xFFFF0000u},
        {"MFASYNC_CALLBACK_QUEUE_ALL", 0xFFFFFFFFu}, {"0xDEAD", 0xDEAD}};
    for (const auto& [name, id] : ids) {
        auto cb = make_cb();
        const u32 h = mgr.queues().put(marshaler, id, 0, cb->addr, 0);
        const Row row = r.row(std::string("MFPutWorkItem(") + name + ")");
        EXPECT_EQ(h, row.hr) << name;
        const std::string f = fired(h, cb);
        EXPECT_EQ("fired=" + f + " thread=" + (f == "1" ? (cb->not_on_worker == 0 ? "different" : "same") : "-"), row.rest) << name;
        EXPECT_EQ(cb->not_mta.load(), 0) << name;
    }
}

TEST_P(MfQueuesTest, QueueIdRulesMatchRecording) {
    const Recording r = plat();
    const std::pair<const char*, u32> ids[] = {
        {"0 UNDEFINED", 0}, {"6", 6}, {"8", 8}, {"0x100", 0x100}, {"0xFFFF", 0xFFFF}, {"0x10000", 0x10000},
        {"INT32_MAX", 0x7FFFFFFF}, {"high bit only", 0x80000000u}, {"0xFFFF high word + 1", 0xFFFF0001u}};
    for (const auto& [name, id] : ids) {
        auto cb = make_cb();
        const u32 h = mgr.queues().put(marshaler, id, 0, cb->addr, 0);
        const Row row = r.row(std::string("MFPutWorkItem(") + name + ")");
        EXPECT_EQ(h, row.hr) << name;
        EXPECT_EQ("fired=" + fired(h, cb), row.rest) << name;
    }
    const u32 q1 = alloc_queue(), q2 = alloc_queue();
    EXPECT_EQ("distinct=" + std::to_string(q1 != q2) + " low16_zero=" + std::to_string((q1 & 0xFFFF) == 0 && (q2 & 0xFFFF) == 0) +
                  " high_bit=" + std::to_string((q1 & 0x80000000u) != 0) +
                  " private_mask_bits=" + std::to_string((q1 & 0xFFFF0000u) != 0),
              r.fact("allocated ids: "));
    for (const auto& [name, id] : {std::pair{"MFPutWorkItem(allocated | 1)", q1 | 1}, std::pair{"MFPutWorkItem(allocated ^ 0x10000)", q1 ^ 0x10000},
                                   std::pair{"MFPutWorkItem(allocated)", q1}}) {
        auto cb = make_cb();
        const u32 h = mgr.queues().put(marshaler, id, 0, cb->addr, 0);
        EXPECT_EQ(h, r.row(name).hr) << name;
        EXPECT_EQ("fired=" + fired(h, cb), r.row(name).rest) << name;
    }
    {
        auto cb = make_cb();
        const GuestAddr key = out_ptr();
        const u32 h = mgr.queues().schedule_callback(marshaler, cb->addr, 0, 300, key);
        const bool early = eventually([&] { return cb->invoked.load() > 0; }, 150);
        const bool late = early || eventually([&] { return cb->invoked.load() > 0; }, 450);
        EXPECT_EQ(h, r.row("MFScheduleWorkItem(+300 ms)").hr);
        EXPECT_EQ("fired_by_150ms=" + std::to_string(early) + " fired_by_600ms=" + std::to_string(late) +
                      " key=" + (rd64(key) ? "nonzero" : "zero"),
                  r.row("MFScheduleWorkItem(+300 ms)").rest);
    }
    EXPECT_EQ(mgr.queues().lock(0xDEAD), r.row("MFLockWorkQueue(0xDEAD)").hr);
    EXPECT_EQ(mgr.queues().unlock(0xDEAD), r.row("MFUnlockWorkQueue(0xDEAD)").hr);
    EXPECT_EQ(mgr.queues().unlock(q2), r.row("MFUnlockWorkQueue(q2)").hr);
    EXPECT_EQ(mgr.queues().lock(q2), r.row("MFLockWorkQueue(freed)").hr);
    GuestAddr o = alloc(4);
    EXPECT_EQ(mgr.queues().allocate_serial(marshaler, q2, o), r.row("MFAllocateSerialWorkQueue(freed)").hr);
    EXPECT_EQ(mgr.queues().allocate_serial(marshaler, 0xDEAD, o), r.row("MFAllocateSerialWorkQueue(0xDEAD)").hr);
    {
        auto cb = make_cb();
        const u32 h = mgr.queues().put(marshaler, rd32(o), 0, cb->addr, 0);
        EXPECT_EQ("fired=" + fired(h, cb), r.row("MFPutWorkItem(serial over 0xDEAD)").rest);
        (void)mgr.queues().unlock(rd32(o));
    }
    EXPECT_EQ(mgr.queues().allocate_serial(marshaler, q1, o), r.row("MFAllocateSerialWorkQueue(allocated)").hr);
    GuestAddr o2 = alloc(4);
    EXPECT_EQ(mgr.queues().allocate_serial(marshaler, rd32(o), o2), r.row("MFAllocateSerialWorkQueue(serial)").hr);
    {
        auto cb = make_cb();
        const u32 h = mgr.queues().put(marshaler, rd32(o2), 0, cb->addr, 0);
        EXPECT_EQ("fired=" + fired(h, cb), r.row("MFPutWorkItem(serial over serial)").rest);
    }
    EXPECT_EQ(mgr.queues().allocate_serial(marshaler, 1, 0), r.row("MFAllocateSerialWorkQueue(STANDARD, NULL)").hr);
    EXPECT_EQ(mgr.queues().allocate(marshaler, 0, 0), r.row("MFAllocateWorkQueue(NULL)").hr);
    EXPECT_EQ(mgr.queues().mmcss_task_id(marshaler, 1, 0), r.row("MFGetWorkQueueMMCSSTaskId(STANDARD, NULL)").hr);
    EXPECT_EQ(mgr.queues().mmcss_priority(marshaler, 1, 0), r.row("MFGetWorkQueueMMCSSPriority(STANDARD, NULL)").hr);
    GuestAddr t = alloc(4);
    fill(t, 4, 0xCC);
    EXPECT_EQ(mgr.queues().mmcss_task_id(marshaler, 1, t), r.row("MFGetWorkQueueMMCSSTaskId(STANDARD)").hr);
    EXPECT_EQ(rd32(t) == 0xCCCCCCCCu ? "unchanged" : "written", r.row("MFGetWorkQueueMMCSSTaskId(STANDARD)").rest);
    EXPECT_EQ(mgr.queues().mmcss_priority(marshaler, 1, t), r.row("MFGetWorkQueueMMCSSPriority(STANDARD)").hr);
    EXPECT_EQ(std::to_string(static_cast<i32>(rd32(t))), r.row("MFGetWorkQueueMMCSSPriority(STANDARD)").rest);
    fill(t, 4, 0xCC);
    EXPECT_EQ(mgr.queues().mmcss_task_id(marshaler, 0xDEAD, t), r.row("MFGetWorkQueueMMCSSTaskId(0xDEAD)").hr);
}

TEST_P(MfQueuesTest, LockUnlockAndAllocatedQueuesMatchRecording) {
    const Recording r = core();
    const u32 q = alloc_queue();
    EXPECT_EQ((q & 0xFFFF0000u) == q ? "yes" : "no", r.row("allocated id is private-range").rest);
    auto cb = make_cb();
    EXPECT_EQ("fired=" + fired(mgr.queues().put(marshaler, q, 0, cb->addr, 0), cb) + " thread=different",
              r.row("MFPutWorkItem(allocated)").rest);
    EXPECT_EQ(mgr.queues().lock(q), r.row("MFLockWorkQueue(allocated)").hr);
    EXPECT_EQ(mgr.queues().unlock(q), r.row("MFUnlockWorkQueue 1").hr);
    EXPECT_EQ(mgr.queues().unlock(q), r.row("MFUnlockWorkQueue 2 (allocation ref)").hr);
    auto cb2 = make_cb();
    const u32 h = mgr.queues().put(marshaler, q, 0, cb2->addr, 0);
    EXPECT_EQ(h, r.row("MFPutWorkItem(freed)").hr);
    EXPECT_EQ("fired=" + fired(h, cb2) + " thread=-", r.row("MFPutWorkItem(freed)").rest);
    EXPECT_EQ(mgr.queues().unlock(q), r.row("MFUnlockWorkQueue 3 unbalanced").hr);
    EXPECT_EQ(mgr.queues().lock(1), r.row("MFLockWorkQueue(STANDARD)").hr);
    EXPECT_EQ(mgr.queues().unlock(1), r.row("MFUnlockWorkQueue(STANDARD)").hr);
    EXPECT_EQ(mgr.queues().unlock(0xDEAD), r.row("MFUnlockWorkQueue(0xDEAD)").hr);
    for (const auto& [name, type] : {std::pair{"MF_STANDARD_WORKQUEUE", 0u}, std::pair{"MF_WINDOW_WORKQUEUE", 1u},
                                     std::pair{"MF_MULTITHREADED_WORKQUEUE", 2u}}) {
        const GuestAddr o = alloc(4);
        EXPECT_EQ(mgr.queues().allocate(marshaler, type, o), r.row(std::string("MFAllocateWorkQueueEx(") + name + ")").hr);
        auto c = make_cb();
        EXPECT_EQ("fired=" + fired(mgr.queues().put(marshaler, rd32(o), 0, c->addr, 0), c) + " thread=different",
                  r.row(std::string("MFPutWorkItem(") + name + ")").rest);
        (void)mgr.queues().unlock(rd32(o));
    }
    for (i32 p : {-1, 0, 1}) {
        auto c = make_cb();
        const u32 hp = mgr.queues().put(marshaler, 1, p, c->addr, 0);
        EXPECT_EQ("fired=" + fired(hp, c), r.row("MFPutWorkItem2(STANDARD, " + std::to_string(p) + ")").rest);
    }
}

TEST_P(MfQueuesTest, FreeWithItemsInFlightRunsThem) {
    const u32 q = alloc_queue();
    auto cb = make_cb();
    cb->sleep_ms = 20;
    for (int i = 0; i < 4; ++i) ASSERT_EQ(mgr.queues().put(marshaler, q, 0, cb->addr, 0), S_OK_HR);
    EXPECT_EQ(mgr.queues().unlock(q), S_OK_HR);  // freed while items wait
    EXPECT_TRUE(eventually([&] { return cb->invoked.load() == 4; }));
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; }));
}

TEST_P(MfQueuesTest, SerialQueueIsOrderedAndExclusive) {
    const Recording r = core();
    const GuestAddr o = alloc(4);
    ASSERT_EQ(mgr.queues().allocate_serial(marshaler, MfWorkQueues::kMultithreaded, o), r.row("MFAllocateSerialWorkQueue(MULTITHREADED)").hr);
    auto cb = make_cb();
    cb->sleep_ms = 5;
    std::vector<GuestAddr> states;
    for (int i = 0; i < 8; ++i) states.push_back(make_fake());
    cb->hook = [&](Marshaler&, GuestAddr res) {
        auto ro = mgr.async().find(res);
        std::lock_guard<std::mutex> lock(cb->mu);
        for (int i = 0; i < 8; ++i) if (ro && ro->state() == states[i]) cb->order.push_back(i);
    };
    for (int i = 0; i < 8; ++i) ASSERT_EQ(mgr.queues().put(marshaler, rd32(o), 0, cb->addr, states[i]), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return cb->invoked.load() == 8; }));
    bool ordered = true;
    for (int i = 0; i < 8; ++i) ordered = ordered && cb->order.size() == 8 && cb->order[i] == i;
    EXPECT_EQ("ran=" + std::to_string(cb->invoked.load()) + " ordered=" + std::to_string(ordered) +
                  " parallel=" + std::to_string(cb->max_parallel.load() > 1),
              r.fact("serial queue 8 items: "));
}

TEST_P(MfQueuesTest, MultithreadedQueueRunsInParallel) {
    const Recording r = core();
    auto cb = make_cb();
    std::atomic<int> arrived{0};
    cb->hook = [&](Marshaler&, GuestAddr) {
        ++arrived;
        (void)eventually([&] { return arrived.load() >= 2; }, 1000);  // a barrier of two
    };
    for (int i = 0; i < 8; ++i) ASSERT_EQ(mgr.queues().put(marshaler, MfWorkQueues::kMultithreaded, 0, cb->addr, 0), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return cb->invoked.load() == 8; }, 4000));
    EXPECT_EQ("ran=8 parallel=" + std::to_string(cb->max_parallel.load() > 1), r.fact("MULTITHREADED queue 8 items: "));
}

TEST_P(MfQueuesTest, PriorityOrdersWithinQueue) {
    const u32 q = alloc_queue();
    auto gate = make_cb();
    std::atomic<bool> open{false};
    gate->hook = [&](Marshaler&, GuestAddr) { (void)eventually([&] { return open.load(); }, 2000); };
    ASSERT_EQ(mgr.queues().put(marshaler, q, 0, gate->addr, 0), S_OK_HR);  // holds the single worker
    ASSERT_TRUE(eventually([&] { return gate->in_flight.load() == 1; }));
    auto cb = make_cb();
    const GuestAddr lo = make_fake(), mid = make_fake(), hi = make_fake(), mid2 = make_fake();
    cb->hook = [&](Marshaler&, GuestAddr res) {
        auto ro = mgr.async().find(res);
        const GuestAddr s = ro ? ro->state() : 0;
        std::lock_guard<std::mutex> lock(cb->mu);
        cb->order.push_back(s == hi ? 3 : s == mid ? 2 : s == mid2 ? 1 : 0);
    };
    ASSERT_EQ(mgr.queues().put(marshaler, q, -1, cb->addr, lo), S_OK_HR);
    ASSERT_EQ(mgr.queues().put(marshaler, q, 0, cb->addr, mid), S_OK_HR);
    ASSERT_EQ(mgr.queues().put(marshaler, q, 1, cb->addr, hi), S_OK_HR);
    ASSERT_EQ(mgr.queues().put(marshaler, q, 0, cb->addr, mid2), S_OK_HR);
    open = true;
    ASSERT_TRUE(eventually([&] { return cb->invoked.load() == 4; }));
    EXPECT_EQ(cb->order, (std::vector<int>{3, 2, 1, 0}));  // higher first, FIFO among equals
    (void)mgr.queues().unlock(q);
}

TEST_P(MfQueuesTest, ScheduleAndCancelMatchRecording) {
    const Recording r = core();
    auto cb = make_cb();
    GuestAddr key = out_ptr();
    u32 h = mgr.queues().schedule_callback(marshaler, cb->addr, 0, -50, key);
    EXPECT_EQ("fired=" + fired(h, cb) + " key=" + (rd64(key) ? "nonzero" : "zero"), r.row("MFScheduleWorkItem(-50 ms)").rest);
    EXPECT_EQ(cb->not_on_worker.load(), 0);
    EXPECT_EQ(mgr.queues().cancel(marshaler, rd64(key)), r.row("MFCancelWorkItem after it ran").hr);
    auto c2 = make_cb();
    key = out_ptr();
    EXPECT_EQ(mgr.queues().schedule_callback(marshaler, c2->addr, 0, -500, key), r.row("MFScheduleWorkItem(-500 ms)").hr);
    EXPECT_EQ(mgr.queues().cancel(marshaler, rd64(key)), r.row("MFCancelWorkItem before it ran").hr);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    EXPECT_EQ(std::to_string(c2->invoked.load()), r.row("cancelled item fired").rest);
    EXPECT_EQ(mgr.queues().cancel(marshaler, rd64(key)), r.row("MFCancelWorkItem twice").hr);
    EXPECT_EQ(mgr.queues().cancel(marshaler, 0), r.row("MFCancelWorkItem(0)").hr);
    auto c3 = make_cb();
    h = mgr.queues().schedule_callback(marshaler, c3->addr, 0, 50, 0);
    EXPECT_EQ("fired=" + fired(h, c3), r.row("MFScheduleWorkItem(+50 ms)").rest);
    // Ex forms with a result.
    auto c4 = make_cb();
    GuestAddr res = new_result(0, c4, 0);
    key = out_ptr();
    h = mgr.queues().schedule(marshaler, res, -50, key);
    EXPECT_EQ(h, r.row("MFScheduleWorkItemEx(-50 ms)").hr);
    const std::string f4 = fired(h, c4);
    EXPECT_EQ("fired=" + f4 + " key=" + (rd64(key) ? "nonzero" : "zero") + " result=" +
                  (c4->results.size() == 1 && c4->results[0] == res ? "same" : "other"),
              r.row("MFScheduleWorkItemEx(-50 ms)").rest);
    (void)release(MfIface::AsyncResult, res);
    auto c5 = make_cb();
    res = new_result(0, c5, 0);
    key = out_ptr();
    EXPECT_EQ(mgr.queues().schedule(marshaler, res, -500, key), r.row("MFScheduleWorkItemEx(-500 ms)").hr);
    EXPECT_EQ(mgr.queues().cancel(marshaler, rd64(key)), r.row("MFCancelWorkItem(Ex item before it ran)").hr);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    EXPECT_EQ(std::to_string(c5->invoked.load()), r.row("cancelled Ex item fired (800 ms)").rest);
    (void)release(MfIface::AsyncResult, res);
    auto c6 = make_cb();
    res = new_result(0, c6, 0);
    EXPECT_EQ("fired=" + fired(mgr.queues().schedule(marshaler, res, 0, 0), c6), r.row("MFScheduleWorkItemEx(0)").rest);
    (void)release(MfIface::AsyncResult, res);
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; }));
}

TEST_P(MfQueuesTest, PutWorkItemExUsesGuestPCallback) {
    const Recording r = core();
    // A result the guest implemented itself, as MFASYNCRESULT in guest memory
    // (Learn "Custom Asynchronous Result Objects"): pCallback at its offset.
    auto cb = make_cb();
    const GuestAddr guest_result = make_fake({MfObjectTable::iid(MfIface::AsyncResult)});
    const MfAsyncLayout L = MfAsyncLayout::of(is64);
    ASSERT_TRUE(marshaler.write_ptr(guest_result + L.callback, cb->addr).is_ok());
    fake(guest_result).slots[4] = [](Marshaler&, const u64*, usize) { return E_ABORT_HR; };  // GetStatus
    EXPECT_EQ(mgr.queues().put_result(marshaler, 1, 0, guest_result), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return cb->invoked.load() == 1; }));
    EXPECT_EQ(cb->results[0], guest_result);
    EXPECT_EQ(cb->statuses[0], E_ABORT_HR);
    EXPECT_TRUE(eventually([&] { return fake_refs(guest_result) == 1u; }));
    // Stock result with status E_ABORT (recorded "result=same status=80004004").
    auto c2 = make_cb();
    const GuestAddr res = new_result(0, c2, 0);
    (void)hr(MfIface::AsyncResult, res, SetStatus, {E_ABORT_HR});
    const u32 h = mgr.queues().put_result(marshaler, 1, 0, res);
    const Row row = r.row("MFPutWorkItemEx(STANDARD, result status E_ABORT)");
    EXPECT_EQ(h, row.hr);
    const std::string f = fired(h, c2);
    char st[16];
    std::snprintf(st, sizeof st, "%08x", c2->statuses.empty() ? 0u : c2->statuses[0]);
    EXPECT_EQ("fired=" + f + " result=" + (c2->results.size() == 1 && c2->results[0] == res ? "same" : "other") + " status=" + st, row.rest);
    EXPECT_EQ(mgr.queues().put_result(marshaler, 0xFFFF0000u, 0, res), r.row("MFPutWorkItemEx(PRIVATE_MASK)").hr);
    EXPECT_EQ(release(MfIface::AsyncResult, res), 0u);
}

TEST_P(MfQueuesTest, GetParametersNeverStopsTheItem) {
    const Recording r = core();
    for (const auto& [name, phr, flags] : {std::tuple{"GetParameters FAST_IO_PROCESSING_CALLBACK", S_OK_HR, 1u},
                                           std::tuple{"GetParameters SIGNAL_CALLBACK", S_OK_HR, 2u},
                                           std::tuple{"GetParameters E_FAIL", 0x80004005u, 0u}}) {
        auto cb = make_cb();
        cb->params_hr = phr;
        cb->params_flags = flags;
        const u32 h = mgr.queues().put(marshaler, 1, 0, cb->addr, 0);
        EXPECT_EQ(h, r.row(name).hr);
        EXPECT_EQ("fired=" + fired(h, cb), r.row(name).rest) << name;
    }
}

TEST_P(MfQueuesTest, WaitingItemsMatchRecording) {
    const Recording r = core();
    // A manual-reset guest event, as the probe's CreateEventW(NULL, TRUE, FALSE, NULL).
    const u64 ev = guest_event(true, false);
    const auto set_event = [&](bool v) { set_guest_event(ev, v); };
    auto cb = make_cb();
    GuestAddr res = new_result(0, cb, 0);
    GuestAddr key = out_ptr();
    u32 h = mgr.queues().put_waiting(marshaler, ev, 0, res, key);
    EXPECT_EQ(h, r.row("MFPutWaitingWorkItem(unsignalled event)").hr);
    EXPECT_EQ(std::string("key=") + (rd64(key) ? "nonzero" : "zero"), r.row("MFPutWaitingWorkItem(unsignalled event)").rest);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(std::to_string(cb->invoked.load()), r.row("waiting item fired before SetEvent (300 ms)").rest);
    set_event(true);
    EXPECT_EQ("fired=" + fired(S_OK_HR, cb) + " result=" + (cb->results.size() == 1 && cb->results[0] == res ? "same" : "other") +
                  " status=00000000",
              r.row("waiting item after SetEvent").rest);
    EXPECT_EQ(cb->not_on_worker.load(), 0);
    EXPECT_EQ(mgr.queues().cancel(marshaler, rd64(key)), r.row("MFCancelWorkItem(waiting item after it ran)").hr);
    (void)release(MfIface::AsyncResult, res);
    set_event(false);
    auto c2 = make_cb();
    res = new_result(0, c2, 0);
    key = out_ptr();
    EXPECT_EQ(mgr.queues().put_waiting(marshaler, ev, 0, res, key), r.row("MFPutWaitingWorkItem(second, unsignalled)").hr);
    EXPECT_EQ(mgr.queues().cancel(marshaler, rd64(key)), r.row("MFCancelWorkItem(waiting item before signal)").hr);
    // Recorded: the cancelled waiting item's callback still runs.
    EXPECT_EQ("fired=" + fired(S_OK_HR, c2), r.row("cancelled waiting item after SetEvent (500 ms)").rest.substr(0, 7));
    (void)release(MfIface::AsyncResult, res);
    set_event(true);
    auto c3 = make_cb();
    res = new_result(0, c3, 0);
    EXPECT_EQ("fired=" + fired(mgr.queues().put_waiting(marshaler, ev, 0, res, out_ptr()), c3),
              r.row("MFPutWaitingWorkItem(already signalled event)").rest);
    (void)release(MfIface::AsyncResult, res);
    auto c4 = make_cb();
    res = new_result(0, c4, 0);
    key = out_ptr();
    h = mgr.queues().put_waiting(marshaler, 0, 0, res, key);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ("fired=" + std::to_string(c4->invoked.load()) + " key=" + (rd64(key) ? "nonzero" : "zero"),
              r.row("MFPutWaitingWorkItem(NULL event)").rest);
    EXPECT_EQ(h, r.row("MFPutWaitingWorkItem(NULL event)").hr);
    (void)release(MfIface::AsyncResult, res);
    auto c5 = make_cb();
    res = new_result(0, c5, 0);
    EXPECT_EQ("fired=" + fired(mgr.queues().put_waiting(marshaler, ev, 0, res, 0), c5),
              r.row("MFPutWaitingWorkItem(signalled, NULL key)").rest);
    (void)release(MfIface::AsyncResult, res);
    mgr.queues().begin_shutdown();  // the NULL-event item is dropped with the process
}

TEST_P(MfQueuesTest, PeriodicFiresEveryTenMsAndRemoveWaits) {
    const Recording r = core();
    std::atomic<int> calls{0};
    std::atomic<int> off_worker{0};
    const GuestAddr ctx = make_fake();
    const GuestAddr fn = 0x00ABC000;
    mgr.services().function_call = [&](Marshaler&, GuestAddr f, const u64* a, usize n) -> u64 {
        EXPECT_EQ(f, fn);
        EXPECT_EQ(n, 1u);
        EXPECT_EQ(a[0], ctx);
        if (!is_guest_worker(std::this_thread::get_id())) ++off_worker;
        ++calls;
        return 0;
    };
    const GuestAddr key = alloc(4);
    EXPECT_EQ(mgr.queues().add_periodic(marshaler, fn, ctx, key), r.row("MFAddPeriodicCallback").hr);
    EXPECT_EQ(fake_refs(ctx), 2u);  // context held while registered
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(mgr.queues().remove_periodic(marshaler, rd32(key)), r.row("MFRemovePeriodicCallback").hr);
    EXPECT_EQ(std::to_string(calls.load() >= 2 ? 1 : 0), r.fact("periodic fired>=2 in 200 ms: "));
    EXPECT_EQ(off_worker.load(), 0);
    EXPECT_EQ(fake_refs(ctx), 1u);
    const int after = calls.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(calls.load(), after);  // nothing runs after the removal returned
    EXPECT_EQ(std::to_string(MfWorkQueues::timer_periodicity_ms()), r.row("MFGetTimerPeriodicity").rest);
    EXPECT_EQ(mgr.queues().remove_periodic(marshaler, rd32(key)), r.row("MFRemovePeriodicCallback twice").hr);
}

TEST_P(MfQueuesTest, MmcssRowsMatchRecording) {
    const Recording r = core();
    const auto wstr = [&](const std::u16string& s) {
        const GuestAddr p = alloc((s.size() + 1) * 2);
        for (usize i = 0; i <= s.size(); ++i) (void)memory.write_u16(p + i * 2, i < s.size() ? s[i] : 0);
        return p;
    };
    const u32 q = alloc_queue();
    const GuestAddr len = alloc(4), cls = alloc(128);
    ASSERT_TRUE(memory.write_u32(len, 0xCCCCCCCCu).is_ok());
    EXPECT_EQ(mgr.queues().mmcss_class(marshaler, q, 0, len), r.row("MFGetWorkQueueMMCSSClass(allocated, NULL) length").hr);
    EXPECT_EQ(rd32(len) == 0xCCCCCCCCu ? "unchanged" : "written", r.row("MFGetWorkQueueMMCSSClass(allocated, NULL) length").rest);
    (void)memory.write_u32(len, 0);
    EXPECT_EQ(mgr.queues().mmcss_class(marshaler, q, cls, len), r.row("MFGetWorkQueueMMCSSClass(allocated, 0-length) length").hr);
    EXPECT_EQ(std::to_string(rd32(len)), r.row("MFGetWorkQueueMMCSSClass(allocated, 0-length) length").rest);
    (void)memory.write_u32(len, 0);
    EXPECT_EQ(mgr.queues().mmcss_class(marshaler, 1, cls, len), r.row("MFGetWorkQueueMMCSSClass(STANDARD, 0-length) length").hr);
    EXPECT_EQ(std::to_string(rd32(len)), r.row("MFGetWorkQueueMMCSSClass(STANDARD, 0-length) length").rest);
    (void)memory.write_u32(len, 64);
    EXPECT_EQ(mgr.queues().mmcss_class(marshaler, 1, cls, len), r.row("MFGetWorkQueueMMCSSClass(STANDARD, 64) length").hr);
    EXPECT_EQ(std::to_string(rd32(len)), r.row("MFGetWorkQueueMMCSSClass(STANDARD, 64) length").rest);

    auto done = make_cb();
    done->keep = true;
    EXPECT_EQ(mgr.queues().begin_register_mmcss(marshaler, q, wstr(u"Audio"), 0, 0, done->addr, 0),
              r.row("MFBeginRegisterWorkQueueWithMMCSS(allocated, Audio, task 0)").hr);
    ASSERT_TRUE(eventually([&] { return done->invoked.load() == 1; }));
    const GuestAddr task = alloc(4);
    EXPECT_EQ(mgr.queues().end_register_mmcss(marshaler, done->results[0], task), r.row("MFEndRegisterWorkQueueWithMMCSS").hr);
    EXPECT_EQ(std::string("task=") + (rd32(task) ? "nonzero" : "zero"), r.row("MFEndRegisterWorkQueueWithMMCSS").rest);
    (void)memory.write_u32(len, 64);
    EXPECT_EQ(mgr.queues().mmcss_class(marshaler, q, cls, len), r.row("MFGetWorkQueueMMCSSClass(registered)").hr);
    std::u16string got;
    for (u32 i = 0; memory.read_u16(cls + i * 2).value() != 0; ++i) got.push_back(static_cast<char16_t>(memory.read_u16(cls + i * 2).value()));
    EXPECT_EQ(std::string("class=") + (got == u"Audio" ? "Audio" : "?") + " length=" + std::to_string(rd32(len)),
              r.row("MFGetWorkQueueMMCSSClass(registered)").rest);
    EXPECT_EQ(mgr.queues().mmcss_task_id(marshaler, q, task), r.row("MFGetWorkQueueMMCSSTaskId(registered)").hr);
    EXPECT_EQ(mgr.queues().mmcss_priority(marshaler, q, task), r.row("MFGetWorkQueueMMCSSPriority(registered)").hr);
    EXPECT_EQ(std::to_string(rd32(task)), r.row("MFGetWorkQueueMMCSSPriority(registered)").rest);
    auto c = make_cb();
    EXPECT_EQ("fired=" + fired(mgr.queues().put(marshaler, q, 0, c->addr, 0), c) + " thread=different",
              r.row("MFPutWorkItem(MMCSS-registered queue)").rest);
    auto un = make_cb();
    un->keep = true;
    EXPECT_EQ(mgr.queues().begin_unregister_mmcss(marshaler, q, un->addr, 0), r.row("MFBeginUnregisterWorkQueueWithMMCSS").hr);
    ASSERT_TRUE(eventually([&] { return un->invoked.load() == 1; }));
    EXPECT_EQ(mgr.queues().end_unregister_mmcss(marshaler, un->results[0]), r.row("MFEndUnregisterWorkQueueWithMMCSS").hr);
    (void)memory.write_u32(len, 64);
    EXPECT_EQ(mgr.queues().mmcss_class(marshaler, q, cls, len), r.row("MFGetWorkQueueMMCSSClass(after unregister)").hr);
    EXPECT_EQ("length=" + std::to_string(rd32(len)), r.row("MFGetWorkQueueMMCSSClass(after unregister)").rest);
    auto ex = make_cb();
    ex->keep = true;
    EXPECT_EQ(mgr.queues().begin_register_mmcss(marshaler, q, wstr(u"Playback"), 0, 1, ex->addr, 0),
              r.row("MFBeginRegisterWorkQueueWithMMCSSEx(allocated, Playback, priority 1)").hr);
    ASSERT_TRUE(eventually([&] { return ex->invoked.load() == 1; }));
    EXPECT_EQ(mgr.queues().end_register_mmcss(marshaler, ex->results[0], task), S_OK_HR);
    EXPECT_EQ(mgr.queues().mmcss_priority(marshaler, q, task), S_OK_HR);
    EXPECT_EQ(std::to_string(rd32(task)), r.row("MFGetWorkQueueMMCSSPriority(Ex registered)").rest);
    EXPECT_EQ(mgr.queues().begin_register_mmcss(marshaler, q, wstr(u"NoSuchMMCSSClass"), 0, 0, ex->addr, 0),
              r.row("MFBeginRegisterWorkQueueWithMMCSS(unknown class)").hr);
    auto st = make_cb();
    st->keep = true;
    EXPECT_EQ(mgr.queues().begin_register_mmcss(marshaler, 1, wstr(u"Audio"), 0, 0, st->addr, 0),
              r.row("MFBeginRegisterWorkQueueWithMMCSS(STANDARD)").hr);
    ASSERT_TRUE(eventually([&] { return st->invoked.load() == 1; }));
    EXPECT_EQ(mgr.queues().end_register_mmcss(marshaler, st->results[0], task), r.row("MFEndRegisterWorkQueueWithMMCSS(STANDARD)").hr);
    EXPECT_EQ(mgr.queues().register_platform_mmcss(marshaler, wstr(u"Audio"), task, 0),
              r.row("MFRegisterPlatformWithMMCSS(Audio, task 0, priority 0)").hr);
    EXPECT_NE(rd32(task), 0u);  // recorded task=nonzero
    EXPECT_EQ(mgr.queues().unregister_platform_mmcss(), r.row("MFUnregisterPlatformFromMMCSS").hr);
    EXPECT_EQ(mgr.queues().unregister_platform_mmcss(), r.row("MFUnregisterPlatformFromMMCSS twice").hr);
    EXPECT_EQ(mgr.queues().register_platform_mmcss(marshaler, wstr(u"NoSuchMMCSSClass"), task, 0),
              r.row("MFRegisterPlatformWithMMCSS(unknown class)").hr);
    // Shared queues.
    const GuestAddr sq = alloc(4), stask = alloc(4);
    (void)memory.write_u32(stask, 0);
    EXPECT_EQ(mgr.queues().lock_shared(marshaler, wstr(u"Audio"), 0, stask, sq), r.row("MFLockSharedWorkQueue(Audio)").hr);
    auto sc = make_cb();
    EXPECT_EQ("fired=" + fired(mgr.queues().put(marshaler, rd32(sq), 0, sc->addr, 0), sc) + " thread=different",
              r.row("MFPutWorkItem(shared Audio)").rest);
    EXPECT_EQ(mgr.queues().unlock(rd32(sq)), r.row("MFUnlockWorkQueue(shared Audio)").hr);
    EXPECT_EQ(mgr.queues().lock_shared(marshaler, wstr(u"NoSuchMMCSSClass"), 0, stask, sq), r.row("MFLockSharedWorkQueue(unknown class)").hr);
    (void)mgr.queues().unlock(q);
    for (const auto& c : {done, un, ex, st})
        for (GuestAddr res : c->results) (void)mgr.table().release(marshaler, res);
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; }));
}

TEST_P(MfQueuesTest, TrackedSampleFinalReleaseInvokesAllocatorOnWorker) {
    const Recording r = core();
    const GuestAddr out = out_ptr();
    ASSERT_EQ(mgr.samples().create_tracked(marshaler, out), S_OK_HR);
    const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
    auto [hs, s] = qi(MfIface::TrackedSample, t, MfObjectTable::iid(MfIface::Sample));
    ASSERT_EQ(hs, S_OK_HR);
    auto cb = make_cb();
    const GuestAddr state = make_fake();
    std::string seen;
    cb->hook = [&](Marshaler&, GuestAddr res) {
        auto ro = mgr.async().find(res);
        if (!ro) return;
        auto obj = mgr.table().find(ro->object());
        // GetObject AddRefs the sample: the result's reference + that one.
        const u32 refs = obj ? obj->object->refs.load() + 1 : 0;
        seen = std::string("state=") + (ro->state() == state ? "same" : "other") +
               " object=" + (obj && obj->object.get() == mgr.table().find(s)->object.get() ? "sample" : "other") +
               " sample_ref=" + std::to_string(refs);
    };
    EXPECT_EQ(hr(MfIface::TrackedSample, t, 3, {cb->addr, state}), r.row("SetAllocator(callback, state)").hr);
    EXPECT_EQ(std::to_string(cb->invoked.load()), r.row("invoked before release").rest);
    EXPECT_EQ(release(MfIface::Sample, s), 1u);
    EXPECT_EQ(std::to_string(release(MfIface::TrackedSample, t)), r.row("Release tracked (interface ref)").rest);
    ASSERT_TRUE(eventually([&] { return cb->invoked.load() == 1; }));
    EXPECT_EQ(cb->not_on_worker.load(), 0);
    EXPECT_EQ("on final release: invoked=1 thread=different " + seen.substr(0, seen.find(" object")) +
                  " state_hr=00000000 get_object=00000000" + seen.substr(seen.find(" object")),
              "on final release: " + r.fact("on final release: "));
    // The queue released the result, so the sample is gone (no allocator now).
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; }));
    EXPECT_TRUE(eventually([&] { return fake_refs(state) == 1u && fake_refs(cb->addr) == 1u; }));
}

TEST_P(MfQueuesTest, AllGuestRefsBalanceAfterCancelAndShutdown) {
    auto cb = make_cb();
    const GuestAddr state = make_fake();
    const u32 q = alloc_queue();
    for (int i = 0; i < 3; ++i) ASSERT_EQ(mgr.queues().put(marshaler, q, 0, cb->addr, state), S_OK_HR);
    GuestAddr key = out_ptr();
    ASSERT_EQ(mgr.queues().schedule_callback(marshaler, cb->addr, state, -10000, key), S_OK_HR);
    EXPECT_EQ(mgr.queues().cancel(marshaler, rd64(key)), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return cb->invoked.load() == 3; }));
    (void)mgr.queues().unlock(q);
    EXPECT_TRUE(eventually([&] { return fake_refs(state) == 1u && fake_refs(cb->addr) == 1u; }));
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; }));
    EXPECT_EQ(mgr.platform_locks(), 0u);
}

TEST_P(MfQueuesTest, BeginShutdownStopsEveryWorker) {
    for (u32 id : {1u, 2u, 3u, 5u, 7u}) {
        auto cb = make_cb();
        ASSERT_EQ(mgr.queues().put(marshaler, id, 0, cb->addr, 0), S_OK_HR);
        ASSERT_TRUE(eventually([&] { return cb->invoked.load() == 1; }));
    }
    EXPECT_GT(mgr.queues().live_workers(), 0u);
    mgr.queues().begin_shutdown();
    EXPECT_EQ(mgr.queues().live_workers(), 0u);
    join_threads();
    auto cb = make_cb();
    EXPECT_NE(mgr.queues().put(marshaler, 1, 0, cb->addr, 0), S_OK_HR);  // no queue after shutdown
}

TEST_P(MfQueuesTest, CancelledAndSignalledWaitingItemStatusMatchRecording) {
    // mf_m1_addenda_probe "Recorded-gap choices".
    const Recording r = Recording::load("mf_m1_addenda_probe", is64 ? 64 : 32);
    const u64 ev = guest_event(true, false);
    auto cb = make_cb();
    GuestAddr res = new_result(0, cb, 0);
    GuestAddr key = out_ptr();
    EXPECT_EQ(mgr.queues().put_waiting(marshaler, ev, 0, res, key), r.row("MFPutWaitingWorkItem(unsignalled)").hr);
    EXPECT_EQ(mgr.async().set_status(marshaler, res, 0x12345678u), S_OK_HR);
    EXPECT_EQ(mgr.queues().cancel(marshaler, rd64(key)), r.row("MFCancelWorkItem(pending waiting item)").hr);
    const bool at_cancel = eventually([&] { return cb->invoked.load() > 0; }, 1000);
    char line[96];
    std::snprintf(line, sizeof line, "fired_within_1s=%d status=%08x", at_cancel ? 1 : 0,
                  at_cancel ? cb->statuses.at(0) : 0u);
    EXPECT_EQ(line, r.fact("cancelled waiting item: "));
    set_guest_event(ev, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    std::snprintf(line, sizeof line, "fired_again=%d invoked=%d", cb->invoked.load() > 1 ? 1 : 0, cb->invoked.load());
    EXPECT_EQ(line, r.fact("cancelled waiting item after SetEvent: "));
    (void)release(MfIface::AsyncResult, res);
    set_guest_event(ev, false);
    auto c2 = make_cb();
    res = new_result(0, c2, 0);
    EXPECT_EQ(mgr.async().set_status(marshaler, res, 0x12345678u), S_OK_HR);
    const u32 h = mgr.queues().put_waiting(marshaler, ev, 0, res, out_ptr());
    set_guest_event(ev, true);
    const bool fired_ok = eventually([&] { return c2->invoked.load() > 0; }, 2000);
    std::snprintf(line, sizeof line, "%08x fired=%d status=%08x", h, fired_ok ? 1 : 0, fired_ok ? c2->statuses.at(0) : 0u);
    EXPECT_EQ(line, r.row("signalled waiting item").line.substr(std::string("signalled waiting item -> ").size()));
    (void)release(MfIface::AsyncResult, res);
}

TEST_P(MfQueuesTest, WaitQueueBlocksInsteadOfPolling) {
    // One pending item: the wait thread blocks in one guest wait until the
    // event is set; it does not wake every few milliseconds.
    std::atomic<int> waits{0};
    auto real = mgr.services().wait_any;
    mgr.services().wait_any = [&](Marshaler& m, const u64* h, u32 n, u32 t) {
        ++waits;
        return real(m, h, n, t);
    };
    const u64 ev = guest_event(true, false);
    auto cb = make_cb();
    const GuestAddr res = new_result(0, cb, 0);
    ASSERT_EQ(mgr.queues().put_waiting(marshaler, ev, 0, res, out_ptr()), S_OK_HR);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_LE(waits.load(), 3);  // the thread's first wait (+ the put's wake), not ~150 polls
    EXPECT_EQ(cb->invoked.load(), 0);
    set_guest_event(ev, true);
    EXPECT_TRUE(eventually([&] { return cb->invoked.load() == 1; }));
    EXPECT_EQ(cb->not_on_worker.load(), 0);
    (void)release(MfIface::AsyncResult, res);
    mgr.queues().begin_shutdown();
    mgr.services().wait_any = real;
}

TEST_P(MfQueuesTest, WaitQueueWaitsOnMoreThanSixtyThreeEvents) {
    std::vector<u64> evs;
    std::vector<std::shared_ptr<Cb>> cbs;
    std::vector<GuestAddr> results;
    for (int i = 0; i < 70; ++i) {
        evs.push_back(guest_event(true, false));
        cbs.push_back(make_cb());
        results.push_back(new_result(0, cbs.back(), 0));
        ASSERT_EQ(mgr.queues().put_waiting(marshaler, evs.back(), 0, results.back(), out_ptr()), S_OK_HR);
    }
    // The last item is beyond the first wait window; it still fires.
    set_guest_event(evs.back(), true);
    EXPECT_TRUE(eventually([&] { return cbs.back()->invoked.load() == 1; }));
    for (int i = 0; i < 69; ++i) EXPECT_EQ(cbs[i]->invoked.load(), 0) << i;
    for (const GuestAddr r : results) (void)release(MfIface::AsyncResult, r);
    mgr.queues().begin_shutdown();
}

TEST_P(MfQueuesTest, WindowQueueRunsItemsAndPumpsItsMessages) {
    // Learn MFAllocateWorkQueueEx(MF_WINDOW_WORKQUEUE): the queue's thread
    // has a message loop. Items run one at a time on it; messages posted to
    // it while it is idle, or by a callback, are dispatched on it.
    const u32 q = alloc_queue(MfWorkQueues::kTypeWindow);
    auto cb = make_cb();
    std::atomic<int> pumped{0};
    std::thread::id worker;
    std::atomic<bool> same_thread{true};
    cb->hook = [&](Marshaler&, GuestAddr) {
        worker = std::this_thread::get_id();
        post_message(worker, [&](Marshaler&) {
            ++pumped;
            if (std::this_thread::get_id() != worker) same_thread = false;
        });
    };
    ASSERT_EQ(mgr.queues().put(marshaler, q, 0, cb->addr, 0), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return cb->invoked.load() == 1 && pumped.load() == 1; }));
    EXPECT_EQ(cb->not_on_worker.load(), 0);
    EXPECT_EQ(cb->not_mta.load(), 0);
    // Idle: a message posted to the window thread is dispatched there.
    post_message(worker, [&](Marshaler&) {
        ++pumped;
        if (std::this_thread::get_id() != worker) same_thread = false;
    });
    EXPECT_TRUE(eventually([&] { return pumped.load() == 2; }));
    // A second item still runs (the wait ends on the queue's wake event).
    ASSERT_EQ(mgr.queues().put(marshaler, q, 0, cb->addr, 0), S_OK_HR);
    EXPECT_TRUE(eventually([&] { return cb->invoked.load() == 2; }));
    EXPECT_TRUE(same_thread.load());
    EXPECT_EQ(mgr.queues().unlock(q), S_OK_HR);
    EXPECT_TRUE(eventually([&] { return mgr.queues().live_workers() == 0; }));
    std::lock_guard<std::mutex> lock(event_mutex);
    usize live_events = 0;
    for (const auto& [h, e] : events) (void)e, ++live_events;
    EXPECT_EQ(live_events, 0u);  // the queue's wake event was closed with it
}

TEST_P(MfQueuesTest, SharedEmptyClassMatchesRecording) {
    // mf_m1_addenda_probe "MFLockSharedWorkQueue(\"\", ...)".
    const Recording r = Recording::load("mf_m1_addenda_probe", is64 ? 64 : 32);
    const auto wstr = [&](const std::u16string& str) {
        const GuestAddr p = alloc((str.size() + 1) * 2);
        for (usize i = 0; i <= str.size(); ++i) (void)memory.write_u16(p + i * 2, i < str.size() ? str[i] : 0);
        return p;
    };
    GuestAddr task = alloc(4), q3 = alloc(4);
    fill(task, 4, 0xCC);
    fill(q3, 4, 0xCC);
    u32 h = mgr.queues().lock_shared(marshaler, wstr(u""), 0, task, q3);
    char line[128];
    std::snprintf(line, sizeof line, "%08x task=%s queue=%s", h, rd32(task) == 0xCCCCCCCCu ? "untouched" : "set",
                  rd32(q3) == 0xCCCCCCCCu ? "untouched" : "set");
    EXPECT_EQ(line, r.row("MFLockSharedWorkQueue(\"\", task out)").line.substr(std::string("MFLockSharedWorkQueue(\"\", task out) -> ").size()));
    const GuestAddr q1 = alloc(4);
    h = mgr.queues().lock_shared(marshaler, wstr(u""), 0, 0, q1);
    const u32 id = rd32(q1);
    std::snprintf(line, sizeof line, "%08x queue=%s", h, id == 1 ? "standard" : id == 6 ? "multithreaded"
                                                          : (id & 0xFFFF0000u) ? "high-bits" : "other");
    EXPECT_EQ(line, r.row("MFLockSharedWorkQueue(\"\", NULL task)").line.substr(std::string("MFLockSharedWorkQueue(\"\", NULL task) -> ").size()));
    const GuestAddr q2 = alloc(4);
    h = mgr.queues().lock_shared(marshaler, wstr(u""), 0, 0, q2);
    std::snprintf(line, sizeof line, "%08x same=%d", h, rd32(q2) == id ? 1 : 0);
    EXPECT_EQ(line, r.row("MFLockSharedWorkQueue(\"\", NULL task) again").line.substr(std::string("MFLockSharedWorkQueue(\"\", NULL task) again -> ").size()));
    fill(q3, 4, 0xCC);
    h = mgr.queues().lock_shared(marshaler, wstr(u""), 5, 0, q3);
    std::snprintf(line, sizeof line, "%08x same=%d", h, rd32(q3) == id ? 1 : 0);
    EXPECT_EQ(line, r.row("MFLockSharedWorkQueue(\"\", priority 5, NULL task)").line.substr(std::string("MFLockSharedWorkQueue(\"\", priority 5, NULL task) -> ").size()));
    auto cb = make_cb();
    h = mgr.queues().put(marshaler, id, 0, cb->addr, 0);
    const bool f = eventually([&] { return cb->invoked.load() > 0; });
    std::snprintf(line, sizeof line, "%08x fired=%d thread=%s", h, f ? 1 : 0, f && cb->not_on_worker.load() == 0 ? "different" : "same");
    EXPECT_EQ(line, r.row("MFPutWorkItem(shared \"\")").line.substr(std::string("MFPutWorkItem(shared \"\") -> ").size()));
    const GuestAddr len = alloc(4);
    (void)marshaler.write_u32(len, 0);
    EXPECT_EQ(mgr.queues().mmcss_class(marshaler, id, 0, len), r.row("MFGetWorkQueueMMCSSClass(shared \"\", NULL)").hr);
    const GuestAddr buf = alloc(128);
    (void)marshaler.write_u32(len, 64);
    EXPECT_EQ(mgr.queues().mmcss_class(marshaler, id, buf, len), r.row("MFGetWorkQueueMMCSSClass(shared \"\")").hr);
    EXPECT_EQ(memory.read_u16(buf).value(), 0u);
    EXPECT_EQ(rd32(len), 64u);
    const GuestAddr tid = alloc(4);
    fill(tid, 4, 0xCC);
    EXPECT_EQ(mgr.queues().mmcss_task_id(marshaler, id, tid), r.row("MFGetWorkQueueMMCSSTaskId(shared \"\")").hr);
    EXPECT_EQ(rd32(tid), 0xCCCCCCCCu);
    const GuestAddr pri = alloc(4);
    EXPECT_EQ(mgr.queues().mmcss_priority(marshaler, id, pri), r.row("MFGetWorkQueueMMCSSPriority(shared \"\")").hr);
    EXPECT_EQ(std::to_string(static_cast<i32>(rd32(pri))), r.row("MFGetWorkQueueMMCSSPriority(shared \"\")").rest);
    const GuestAddr qa = alloc(4), ta = alloc(4);
    EXPECT_EQ(mgr.queues().lock_shared(marshaler, wstr(u"Audio"), 0, ta, qa), S_OK_HR);
    EXPECT_EQ(std::string("same=") + (rd32(qa) == id ? "1" : "0"), r.row("MFLockSharedWorkQueue(Audio) vs \"\"").rest);
    EXPECT_EQ(mgr.queues().unlock(rd32(qa)), S_OK_HR);
    EXPECT_EQ(mgr.queues().unlock(id), r.row("MFUnlockWorkQueue(shared \"\") 1").hr);
    EXPECT_EQ(mgr.queues().unlock(id), r.row("MFUnlockWorkQueue(shared \"\") 2").hr);
    EXPECT_EQ(mgr.queues().unlock(id), r.row("MFUnlockWorkQueue(shared \"\") 3").hr);
    EXPECT_EQ(mgr.queues().put(marshaler, id, 0, cb->addr, 0), r.row("MFPutWorkItem(shared \"\" after 3 unlocks)").hr);
    EXPECT_EQ(mgr.queues().unlock(id), r.row("MFUnlockWorkQueue(shared \"\") 4").hr);
}

INSTANTIATE_TEST_SUITE_P(, MfQueuesTest, ::testing::Bool(), bits_name);

} // namespace

namespace {

// Production calls begin_shutdown from the process exit wake, which an
// Invoke reaches when the guest's callback calls ExitProcess: the worker
// must not wait (5 s bound) for itself.
TEST_P(MfQueuesTest, ShutdownFromAWorkerDoesNotWaitForItself) {
    auto cb = make_cb();
    std::atomic<long long> took_ms{-1};
    cb->hook = [&](Marshaler&, GuestAddr) {
        const auto t0 = std::chrono::steady_clock::now();
        mgr.queues().begin_shutdown();
        took_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    };
    ASSERT_EQ(mgr.queues().put(marshaler, MfWorkQueues::kStandard, 0, cb->addr, 0), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return took_ms.load() >= 0; }, 8000));
    EXPECT_LT(took_ms.load(), 1000);
}

} // namespace
