// Both-bitness fixture for the Media Foundation platform-core tests: guest
// memory, the registered mfplat.dll thunks, an MfPlatManager with test
// services (task memory, heap memory, guest COM calls into fake guest
// objects, guest threads on real host threads with their own CPU state), and
// helpers for calling interface slots exactly as a guest would (x64 fastcall
// registers + stack, x86 stdcall stack slots, 64-bit by-value arguments split
// over two x86 slots).
#pragma once

#include <gtest/gtest.h>

#include <vitreo/common.hpp>
#include "core/cpu/state/cpu_state.hpp"
#include "capsule/registry/registry.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mfplat.hpp"
#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/media/media_iids.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::mftest {

inline constexpr u32 S_OK_HR = 0;
inline constexpr u32 S_FALSE_HR = 1;
inline constexpr u32 E_NOTIMPL_HR = 0x80004001u;
inline constexpr u32 E_NOINTERFACE_HR = 0x80004002u;
inline constexpr u32 E_POINTER_HR = 0x80004003u;
inline constexpr u32 E_INVALIDARG_HR = 0x80070057u;
inline constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;

/// Parameter of every TEST_P: true = x64 (init_long_mode), false = x86.
inline std::string bits_name(const ::testing::TestParamInfo<bool>& info) {
    return info.param ? "x64" : "x86";
}

/// A guest-implemented COM object: refcount, QI table and per-slot handlers.
struct FakeGuestObject {
    u32 refs{1};
    std::vector<MfGuid> iids;  // answered besides IUnknown
    std::map<u32, std::function<u32(Marshaler&, const u64* args, usize n)>> slots;
    std::vector<u32> calls;    // slot of every call (QI/AddRef/Release included)
    u32 calls_after_free{0};   // calls that arrived with refs already 0 (use after free)
};

class FakeD3D11Bridge;

class MfPlatformFixture : public ::testing::TestWithParam<bool> {
    friend class FakeD3D11Bridge;  // Fake devices and textures are fake guest objects

protected:
    /// Calls Vitreo made through MfRuntime::call (guest vtable calls).
    std::atomic<u32> vtable_calls{0};
    static constexpr GuestAddr STACK_BASE = 0x00080000;   // 16 stacks of 64 KiB
    static constexpr GuestAddr STACK_SIZE = 0x00010000;
    static constexpr u32       STACK_SLOTS = 64;
    static constexpr GuestAddr DATA = 0x01000000;          // 4 MiB test data bump
    static constexpr GuestAddr DATA_SIZE = 0x00400000;
    static constexpr GuestAddr TASK = 0x02000000;          // CoTaskMem substitute
    static constexpr GuestAddr TASK_SIZE = 0x00400000;
    static constexpr GuestAddr FAKES = 0x03000000;         // fake guest COM objects
    static constexpr GuestAddr FAKES_SIZE = 0x00100000;
    static constexpr GuestAddr HEAP = 0x40000000;          // buffer storage, 64 MiB
    static constexpr GuestAddr HEAP_SIZE = 0x04000000;
    static constexpr GuestAddr THUNK_BASE = 0x70000000;

    void SetUp() override {
        is64 = GetParam();
        ASSERT_TRUE(memory.map_region(STACK_BASE, STACK_SIZE * STACK_SLOTS, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(DATA, DATA_SIZE, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(TASK, TASK_SIZE, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(FAKES, FAKES_SIZE, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(HEAP, HEAP_SIZE, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(THUNK_BASE, 0x20000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(MfPlatManager::MFPLAT_SCRATCH_BASE,
                                      MfPlatManager::MFPLAT_SCRATCH_SIZE,
                                      MemoryProtection::ReadWrite).is_ok());
        init_cpu(cpu, 0);
        marshaler.attach_cpu(cpu);
        mgr.set_thunk_registry(&thunks);
        mgr.set_scratch_base(MfPlatManager::MFPLAT_SCRATCH_BASE);
        mgr.set_services(make_services());
        // The staged M1 contracts: reached from ctest only.
        mgr.runtime().staged_contracts = true;
        exports = create_mfplat_thunks(mgr);
        for (usize i = 0; i < exports.entries.size(); ++i) index[exports.entries[i].name] = i;
        DllExports copy = exports;
        ASSERT_TRUE(thunks.register_dll("mfplat.dll", std::move(copy)).is_ok());
        baseline_objects = mgr.live_object_count();
    }

    void TearDown() override {
        mgr.queues().begin_shutdown();
        join_threads();
    }

    /// Poll @p pred for up to @p ms (bounded waits: a bug fails, never hangs).
    template <class F>
    bool eventually(F&& pred, int ms = 2000) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            if (pred()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return pred();
    }
    /// Threads started through start_guest_thread (guest workers).
    bool is_guest_worker(std::thread::id id) {
        std::lock_guard<std::mutex> lock(thread_mutex);
        return worker_ids.count(id) != 0;
    }

    void init_cpu(cpu::CpuState& c, u32 stack_slot) {
        if (is64) c.init_long_mode(); else c.init_protected_mode();
        c.gpr.rsp = STACK_BASE + STACK_SIZE * stack_slot + STACK_SIZE - 0x1000;
    }

    /// Test services; individual tests replace members before use.
    MfPlatServices make_services() {
        MfPlatServices s;
        s.task_alloc = [this](u64 size) -> GuestAddr {
            std::lock_guard<std::mutex> lock(alloc_mutex);
            const GuestAddr p = task_next;
            task_next += (size + 15) & ~u64{15};
            if (task_next > TASK + TASK_SIZE) return 0;
            task_live.insert(p);
            task_top = p;
            ++task_allocs;
            return p;
        };
        s.task_free = [this](GuestAddr p) {
            std::lock_guard<std::mutex> lock(alloc_mutex);
            task_live.erase(p);
            // The newest block freed (an alloc / free pair, e.g. each
            // GetCurrentImage DIB): its space is reused.
            if (p != 0 && p == task_top) {
                task_next = p;
                task_top = 0;
            }
        };
        s.heap_alloc = [this](u64 size, u32 align) -> GuestAddr {
            std::lock_guard<std::mutex> lock(alloc_mutex);
            const u64 a = align == 0 ? 16 : align;
            GuestAddr p = (heap_next + a - 1) & ~(a - 1);
            if (size > HEAP_SIZE || p + size > HEAP + HEAP_SIZE) return 0;
            heap_next = p + ((size + 15) & ~u64{15});
            heap_live[p] = size;
            return p;
        };
        s.heap_free = [this](GuestAddr p) {
            std::lock_guard<std::mutex> lock(alloc_mutex);
            heap_live.erase(p);
            if (heap_live.empty()) heap_next = HEAP;  // reuse the region once all is free
        };
        s.vtable_call = [this](Marshaler& m, GuestAddr punk, u32 slot, const u64* args, usize n) -> u32 {
            vtable_calls.fetch_add(1);
            return fake_call(m, punk, slot, args, n);
        };
        s.start_guest_thread = [this](GuestAddr entry, GuestAddr param) {
            return start_thread(entry, param);
        };
        // ole32's CoCreateFreeThreadedMarshaler as a recording fake: the
        // inner (non-delegating) IUnknown answers IMarshal with an interface
        // whose IUnknown delegates to the outer object (Learn "Aggregation").
        s.create_free_threaded_marshaler = [this](Marshaler& m, GuestAddr outer, GuestAddr out) -> u32 {
            if (out == 0) return E_POINTER_HR;
            const GuestAddr inner = make_fake(), marshal = make_fake();
            ftm_created.fetch_add(1);
            {
                std::lock_guard<std::mutex> lock(fake_mutex);
                FakeGuestObject& in = fakes.at(inner);
                in.slots[0] = [this, inner, marshal, outer](Marshaler& mm, const u64* a, usize) -> u32 {
                    MfGuid iid{};
                    if (!MfAttributeStore::read_guid(mm, static_cast<GuestAddr>(a[1]), iid)) return E_POINTER_HR;
                    GuestAddr t = 0;
                    if (iid == kIID_IUnknown) {
                        t = inner;
                        std::lock_guard<std::mutex> l2(fake_mutex);
                        ++fakes.at(inner).refs;
                    } else if (iid == kIidIMarshal) {
                        t = marshal;
                        mgr.runtime().add_ref(mm, outer);
                    }
                    (void)mm.write_ptr(static_cast<GuestAddr>(a[2]), t);
                    return t ? S_OK_HR : E_NOINTERFACE_HR;
                };
                in.slots[2] = [this, inner](Marshaler&, const u64*, usize) -> u32 {
                    std::lock_guard<std::mutex> l2(fake_mutex);
                    const u32 r = --fakes.at(inner).refs;
                    if (r == 0) ftm_released.fetch_add(1);
                    return r;
                };
                FakeGuestObject& mk = fakes.at(marshal);
                mk.slots[0] = [this, outer](Marshaler& mm, const u64* a, usize) -> u32 {
                    return mgr.runtime().query(mm, outer, static_cast<GuestAddr>(a[1]), static_cast<GuestAddr>(a[2]));
                };
                mk.slots[1] = [this, outer](Marshaler& mm, const u64*, usize) -> u32 {
                    mgr.runtime().add_ref(mm, outer);
                    return 1;
                };
                mk.slots[2] = [this, outer](Marshaler& mm, const u64*, usize) -> u32 { return mgr.runtime().release(mm, outer); };
            }
            return m.write_ptr(out, inner).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        s.com_init_mta = [this](Marshaler&) {
            mta_threads.fetch_add(1);
            std::lock_guard<std::mutex> lock(fake_mutex);
            mta_ids.insert(std::this_thread::get_id());
            return S_OK_HR;
        };
        s.com_uninit = [](Marshaler&) {};
        // Guest events and a per-thread message queue (kernel32 / user32
        // stand-ins): blocking waits on a condition variable, never polls.
        s.create_event = [this]() -> u64 {
            std::lock_guard<std::mutex> lock(event_mutex);
            const u64 h = next_event++;
            events[h] = FakeEvent{};
            return h;
        };
        s.set_event = [this](u64 h) { set_guest_event(h, true); };
        s.close_handle = [this](u64 h) {
            std::lock_guard<std::mutex> lock(event_mutex);
            events.erase(h);
            event_cv.notify_all();
        };
        s.wait_any = [this](Marshaler&, const u64* h, u32 n, u32 timeout) { return wait_events(h, n, timeout, false); };
        s.msg_wait_any = [this](Marshaler&, const u64* h, u32 n, u32 timeout) { return wait_events(h, n, timeout, true); };
        s.pump_messages = [this](Marshaler& m) {
            std::vector<std::function<void(Marshaler&)>> run;
            {
                std::lock_guard<std::mutex> lock(event_mutex);
                auto it = messages.find(std::this_thread::get_id());
                if (it != messages.end()) run.swap(it->second);
            }
            for (auto& f : run) f(m);
        };
        s.registry = std::make_shared<CapsuleMfRegistry>(fixture_registry);
        s.now_100ns = [] {
            return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count() / 100);
        };
        return s;
    }

    // ---- guest events and messages --------------------------------------------
    struct FakeEvent { bool signalled{false}; bool manual{false}; };
    /// A guest event (manual-reset when @p manual) for tests to signal.
    u64 guest_event(bool manual, bool initial) {
        std::lock_guard<std::mutex> lock(event_mutex);
        const u64 h = next_event++;
        events[h] = FakeEvent{initial, manual};
        return h;
    }
    void set_guest_event(u64 h, bool on) {
        std::lock_guard<std::mutex> lock(event_mutex);
        auto it = events.find(h);
        if (it == events.end()) return;
        it->second.signalled = on;
        event_cv.notify_all();
    }
    /// Post a "message" (a function the pump runs) to guest thread @p tid.
    void post_message(std::thread::id tid, std::function<void(Marshaler&)> f) {
        std::lock_guard<std::mutex> lock(event_mutex);
        messages[tid].push_back(std::move(f));
        event_cv.notify_all();
    }
    u32 wait_events(const u64* h, u32 n, u32 timeout, bool with_messages) {
        std::unique_lock<std::mutex> lock(event_mutex);
        const auto tid = std::this_thread::get_id();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
        for (;;) {
            for (u32 i = 0; i < n; ++i) {
                auto it = events.find(h[i]);
                if (it == events.end()) return 0xFFFFFFFFu;  // WAIT_FAILED
                if (it->second.signalled) {
                    if (!it->second.manual) it->second.signalled = false;
                    return i;
                }
            }
            if (with_messages) {
                auto mq = messages.find(tid);
                if (mq != messages.end() && !mq->second.empty()) return n;
            }
            if (timeout == 0) return 0x102u;
            if (timeout == 0xFFFFFFFFu) {
                event_cv.wait(lock);
            } else if (event_cv.wait_until(lock, deadline) == std::cv_status::timeout) {
                return 0x102u;  // WAIT_TIMEOUT
            }
        }
    }

    // ---- fake guest COM objects ---------------------------------------------
    GuestAddr make_fake(std::vector<MfGuid> iids = {}) {
        std::lock_guard<std::mutex> lock(fake_mutex);
        const GuestAddr at = fake_next;
        fake_next += 64;
        FakeGuestObject f;
        f.iids = std::move(iids);
        fakes[at] = std::move(f);
        return at;
    }
    /// A guest-implemented IMFAttributes (or derived) holding @p items:
    /// GetCount (30) and GetItemByIndex (31) answer from them.
    GuestAddr make_fake_attributes(std::vector<MfAttributeStore::Item> items, std::vector<MfGuid> iids = {}) {
        const GuestAddr at = make_fake(std::move(iids));
        auto shared = std::make_shared<std::vector<MfAttributeStore::Item>>(std::move(items));
        FakeGuestObject& f = fake(at);
        f.slots[30] = [shared](Marshaler& m, const u64* a, usize) {
            return m.write_u32(static_cast<GuestAddr>(a[1]), static_cast<u32>(shared->size())).is_ok() ? S_OK_HR
                                                                                                         : E_POINTER_HR;
        };
        f.slots[31] = [this, shared](Marshaler& m, const u64* a, usize) {
            const u32 i = static_cast<u32>(a[1]);
            if (i >= shared->size()) return E_INVALIDARG_HR;
            const auto& it = (*shared)[i];
            (void)MfAttributeStore::write_guid(m, static_cast<GuestAddr>(a[2]), it.key);
            return MfAttributeStore::write_propvariant(mgr.runtime(), m, static_cast<GuestAddr>(a[3]), it);
        };
        return at;
    }
    /// A guest IClassFactory (unknwn.h: CreateInstance 3, LockServer 4).
    /// CreateInstance(pUnkOuter, riid, ppv) makes a new fake object that
    /// answers @p instance_iids (or hands out @p state->instance), counts the
    /// call and records the riid; a failing @p state->create_hr is returned
    /// with *ppv nulled when @p state->writes_null.
    struct FakeFactoryState {
        u32 create_hr{0};
        bool writes_null{true};
        GuestAddr instance{0};
        std::vector<MfGuid> instance_iids;
        std::atomic<u32> create_calls{0};
        std::atomic<u32> lock_calls{0};
        MfGuid last_riid{};
        std::vector<GuestAddr> made;
        std::function<void(Marshaler&)> on_create;  // runs inside CreateInstance (re-entrancy tests)
    };
    GuestAddr make_fake_factory(std::shared_ptr<FakeFactoryState> st) {
        const GuestAddr at = make_fake();
        FakeGuestObject& f = fake(at);
        f.slots[3] = [this, st](Marshaler& m, const u64* a, usize) -> u32 {
            st->create_calls.fetch_add(1);
            (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[2]), st->last_riid);
            if (st->on_create) st->on_create(m);
            const GuestAddr ppv = static_cast<GuestAddr>(a[3]);
            if (st->create_hr != S_OK_HR) {
                if (st->writes_null) (void)m.write_ptr(ppv, 0);
                return st->create_hr;
            }
            GuestAddr obj = st->instance;
            if (obj == 0) {
                obj = make_fake(st->instance_iids);
                st->made.push_back(obj);
            } else {
                std::lock_guard<std::mutex> lock(fake_mutex);
                ++fakes.at(obj).refs;
            }
            return m.write_ptr(ppv, obj).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[4] = [st](Marshaler&, const u64*, usize) -> u32 {
            st->lock_calls.fetch_add(1);
            return S_OK_HR;
        };
        return at;
    }
    /// A guest asynchronous MFT (Learn "Asynchronous MFTs"): IMFTransform,
    /// IMFMediaEventGenerator and IMFShutdown on three cells sharing one
    /// QueryInterface, a real M1 event queue behind the generator, and a real
    /// M1 attribute store with MF_TRANSFORM_ASYNC = MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE
    /// = TRUE. Every method but GetAttributes fails MF_E_TRANSFORM_ASYNC_LOCKED
    /// until MF_TRANSFORM_ASYNC_UNLOCK is set. @p async false: a synchronous
    /// MFT (GetAttributes E_NOTIMPL, no generator).
    struct FakeTransformState {
        GuestAddr tf{0}, gen{0}, sd{0}, queue{0}, store{0};
        bool async{true};
        std::atomic<u32> process_input{0}, process_output{0}, locked_returns{0}, shutdown_calls{0}, status_calls{0};
        std::mutex mu;
        std::vector<std::pair<u32, u64>> messages;
        /// Runs on ProcessMessage (tests queue DrainComplete / Marker from it).
        std::function<void(Marshaler&, u32 type, u64 param)> on_message;
    };
    static constexpr u32 MF_E_TRANSFORM_ASYNC_LOCKED_HR = 0xC00D6D77u;
    std::shared_ptr<FakeTransformState> make_fake_transform(bool async) {
        auto st = std::make_shared<FakeTransformState>();
        st->async = async;
        st->tf = make_fake();
        st->gen = make_fake();
        st->sd = make_fake();
        const MfGuid iid_tf = kIID_IMFTransform;
        const MfGuid iid_gen = kIID_IMFMediaEventGenerator;
        const MfGuid iid_sd = kIID_IMFShutdown;
        const auto qi = [this, st, iid_tf, iid_gen, iid_sd](Marshaler& m, const u64* a, usize) -> u32 {
            MfGuid iid;
            if (!MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), iid)) return E_POINTER_HR;
            GuestAddr target = 0;
            if (iid == kIID_IUnknown || iid == iid_tf) target = st->tf;
            else if (st->async && iid == iid_gen) target = st->gen;
            else if (st->async && iid == iid_sd) target = st->sd;
            (void)m.write_ptr(static_cast<GuestAddr>(a[2]), target);
            if (target == 0) return E_NOINTERFACE_HR;
            std::lock_guard<std::mutex> lock(fake_mutex);
            ++fakes.at(target).refs;
            return S_OK_HR;
        };
        if (async) {
            const GuestAddr qo = out_ptr(), so = out_ptr();
            EXPECT_EQ(mgr.events().create_queue(marshaler, qo), S_OK_HR);
            EXPECT_EQ(mgr.create_object(marshaler, MfIface::Attributes, so), S_OK_HR);
            st->queue = static_cast<GuestAddr>(rd_ptr(qo));
            st->store = static_cast<GuestAddr>(rd_ptr(so));
            auto attrs = mgr.table().find_as<MfAttributeObject>(st->store);
            attrs->attrs.set_u32(marshaler, mf_guid(0xf81a699a, 0x649a, 0x497d, 0x8c, 0x73, 0x29, 0xf8, 0xfe, 0xd6, 0xad, 0x7a), 1);
            attrs->attrs.set_u32(marshaler, mf_guid(0x53476a11, 0x3f13, 0x49fb, 0xac, 0x42, 0xee, 0x27, 0x33, 0xc9, 0x67, 0x88), 1);
        }
        const auto locked = [this, st]() {
            if (!st->async) return false;
            auto attrs = mgr.table().find_as<MfAttributeObject>(st->store);
            const MfGuid unlock = mf_guid(0xe5666d6b, 0x3422, 0x4eb6, 0xa4, 0x21, 0xda, 0x7d, 0xb1, 0xf8, 0xe2, 0x07);
            const bool l = !attrs || attrs->attrs.get_u32(unlock).value_or(0) == 0;
            if (l) st->locked_returns.fetch_add(1);
            return l;
        };
        for (GuestAddr cell : {st->tf, st->gen, st->sd}) fake(cell).slots[0] = qi;
        FakeGuestObject& tf = fake(st->tf);
        tf.slots[8] = [this, st](Marshaler& m, const u64* a, usize) -> u32 {  // GetAttributes
            if (!st->async) return E_NOTIMPL_HR;
            (void)mgr.table().add_ref(st->store);
            return m.write_ptr(static_cast<GuestAddr>(a[1]), st->store).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        tf.slots[23] = [st, locked](Marshaler& m, const u64* a, usize) -> u32 {  // ProcessMessage
            if (locked()) return MF_E_TRANSFORM_ASYNC_LOCKED_HR;
            const u32 type = static_cast<u32>(a[1]);
            const u64 param = m.cpu_is_64bit() ? a[2] : (a[2] & 0xFFFFFFFFu);
            {
                std::lock_guard<std::mutex> lock(st->mu);
                st->messages.emplace_back(type, param);
            }
            if (st->on_message) st->on_message(m, type, param);
            return S_OK_HR;
        };
        tf.slots[24] = [st, locked](Marshaler&, const u64*, usize) -> u32 {  // ProcessInput
            if (locked()) return MF_E_TRANSFORM_ASYNC_LOCKED_HR;
            st->process_input.fetch_add(1);
            return S_OK_HR;
        };
        tf.slots[25] = [st, locked](Marshaler&, const u64*, usize) -> u32 {  // ProcessOutput
            if (locked()) return MF_E_TRANSFORM_ASYNC_LOCKED_HR;
            st->process_output.fetch_add(1);
            return S_OK_HR;
        };
        if (async) {
            FakeGuestObject& gen = fake(st->gen);
            for (u32 slot : {3u, 4u, 5u, 6u}) {  // GetEvent, BeginGetEvent, EndGetEvent, QueueEvent -> the queue
                gen.slots[slot] = [this, st, slot](Marshaler& m, const u64* a, usize k) -> u32 {
                    std::vector<u64> args(a, a + k);
                    args[0] = st->queue;
                    return call_own_cell(st->queue, slot, args.data(), args.size(), m.cpu_is_64bit());
                };
            }
            FakeGuestObject& sd = fake(st->sd);
            sd.slots[3] = [this, st](Marshaler& m, const u64*, usize) -> u32 {  // Shutdown
                st->shutdown_calls.fetch_add(1);
                const u64 args[1] = {st->queue};
                return call_own_cell(st->queue, 9, args, 1, m.cpu_is_64bit());
            };
            sd.slots[4] = [st](Marshaler& m, const u64* a, usize) -> u32 {  // GetShutdownStatus
                st->status_calls.fetch_add(1);
                (void)m.write_u32(static_cast<GuestAddr>(a[1]), 1);
                return S_OK_HR;
            };
        }
        return st;
    }
    /// The MFT queues @p type (with MF_EVENT_MFT_INPUT_STREAM_ID / MF_EVENT_MFT_CONTEXT).
    u32 queue_mft_event(Marshaler& m, FakeTransformState& st, u32 type, u32 stream = 0, u64 context = 0, u32 status = 0) {
        auto q = mgr.table().find_as<MfEventQueueObject>(st.queue);
        if (!q) return E_POINTER_HR;
        const GuestAddr ev = mgr.events().new_event(m, type, MfGuid{}, status, MfAttributeStore::Item{});
        auto eo = mgr.table().find_as<MfMediaEventObject>(ev);
        if (!eo) return E_OUTOFMEMORY_HR;
        if (type == 601) eo->attrs.set_u32(m, mf_guid(0xf29c2cca, 0x7ae6, 0x42d2, 0xb2, 0x84, 0xbf, 0x83, 0x7c, 0xc8, 0x74, 0xe2), stream);
        if (type == 604) eo->attrs.set_u64(m, mf_guid(0xb7cd31f1, 0x899e, 0x4b41, 0x80, 0xc9, 0x26, 0xa8, 0x96, 0xd3, 0x29, 0x77), context);
        const u32 hr = q->queue_event(m, ev);
        (void)mgr.table().release(m, ev);
        return hr;
    }
    /// A guest-implemented UTF-16 string.
    GuestAddr put_wstr(const std::u16string& s) {
        std::vector<u8> b;
        for (char16_t c : s) { b.push_back(static_cast<u8>(c)); b.push_back(static_cast<u8>(c >> 8)); }
        b.push_back(0); b.push_back(0);
        return put_bytes(b);
    }
    FakeGuestObject& fake(GuestAddr at) {
        std::lock_guard<std::mutex> lock(fake_mutex);
        return fakes.at(at);
    }
    u32 fake_refs(GuestAddr at) {
        std::lock_guard<std::mutex> lock(fake_mutex);
        return fakes.at(at).refs;
    }
    /// Calls the object received after its last reference was released.
    u32 fake_calls_after_free(GuestAddr at) {
        std::lock_guard<std::mutex> lock(fake_mutex);
        return fakes.at(at).calls_after_free;
    }
    /// A guest vtable call on one of Vitreo's own cells, as the guest makes
    /// it: the arguments on a fresh CPU state of the caller's bitness (one
    /// stack frame per nesting level of this thread) and the cell's
    /// registered slot thunk.
    static u64 next_stack_serial() {
        static std::atomic<u64> next{1};
        return next.fetch_add(1);
    }
    const u64 m_stack_serial = next_stack_serial();
    u32 call_own_cell(GuestAddr cell, u32 slot, const u64* args, usize n, bool is64_) {
        auto e = mgr.table().find(cell);
        if (!e) return E_NOTIMPL_HR;
        // Keyed by this fixture's own serial, not its address: gtest builds
        // each test's fixture anew and often at the same address, and a
        // stack left from an earlier test's guest memory would lie inside
        // memory this test allocated to something else (arguments
        // overwritten by other threads: a NO_WAIT GetEvent read as 0).
        thread_local std::map<u64, GuestAddr> stacks;
        thread_local int depth = 0;
        GuestAddr& base = stacks[m_stack_serial];
        if (base == 0) base = alloc(0x4000);
        thread_local std::vector<std::string> chain;
        if (depth >= 7) {
            std::string c;
            for (auto& x : chain) c += x + " > ";
            ADD_FAILURE() << "own-cell call nesting too deep: " << c << MfObjectTable::slot_thunk_name(e->iface, slot);
            return E_NOTIMPL_HR;
        }
        cpu::CpuState c;
        if (is64_) c.init_long_mode(); else c.init_protected_mode();
        c.gpr.rsp = base + 0x3F00 - static_cast<GuestAddr>(depth) * 0x800;
        Marshaler tm(memory);
        tm.attach_cpu(c);
        place_args_on(c, std::vector<u64>(args, args + n));
        // As the production callback path does (guest_run_loop_callback.cpp):
        // on x64 the first four slots also travel in XMM0-3, so a float or
        // double argument reaches the callee whichever register it reads.
        if (is64_) {
            for (usize i = 0; i < n && i < 4; ++i) {
                c.sse.xmm[i].u64_[0] = args[i];
                c.sse.xmm[i].u64_[1] = 0;
            }
        }
        const std::string name = MfObjectTable::slot_thunk_name(e->iface, slot);
        auto it = index.find(name);
        if (it == index.end()) return E_NOTIMPL_HR;
        ++depth;
        chain.push_back(name);
        exports.entries[it->second].handler(tm);
        chain.pop_back();
        --depth;
        // An exception the nested method raised unwinds to the outer guest
        // caller (no handler between them in these tests).
        if (c.pending_raise.active && !cpu.pending_raise.active) cpu.pending_raise = c.pending_raise;
        return static_cast<u32>(c.gpr.rax);
    }
    u32 fake_call(Marshaler& m, GuestAddr punk, u32 slot, const u64* args, usize n) {
        std::function<u32(Marshaler&, const u64*, usize)> handler;
        {
            std::lock_guard<std::mutex> lock(fake_mutex);
            if (fakes.find(punk) == fakes.end() && mgr.table().find(punk)) {
                handler = [this, punk, slot, is64_ = m.cpu_is_64bit()](Marshaler&, const u64* a, usize k) {
                    return call_own_cell(punk, slot, a, k, is64_);
                };
            }
        }
        if (handler) return handler(m, args, n);
        {
            std::lock_guard<std::mutex> lock(fake_mutex);
            auto it = fakes.find(punk);
            if (it == fakes.end()) {
                ADD_FAILURE() << "vtable_call on a non-fake object " << std::hex << punk << std::dec << " slot " << slot;
                return E_NOTIMPL_HR;
            }
            FakeGuestObject& f = it->second;
            f.calls.push_back(slot);
            if (f.refs == 0) ++f.calls_after_free;
            EXPECT_EQ(args[0], punk);
            if ((slot == 1 || slot == 2) && f.slots.count(slot) != 0) {
                handler = f.slots[slot];  // a delegating IUnknown (an aggregated interface)
            } else if (slot == 1) {
                return ++f.refs;
            } else if (slot == 2) {
                return --f.refs;
            } else if (slot == 0 && f.slots.count(0) != 0) {
                handler = f.slots[0];  // a test's own QueryInterface (call logging)
            } else if (slot == 0) {
                EXPECT_EQ(n, 3u);
                auto iid = m.read_struct<MfGuid>(static_cast<GuestAddr>(args[1]));
                const bool ok = iid.is_ok() &&
                                (iid.value() == kIID_IUnknown ||
                                 std::find(f.iids.begin(), f.iids.end(), iid.value()) != f.iids.end());
                (void)m.write_ptr(static_cast<GuestAddr>(args[2]), ok ? punk : 0);
                if (ok) ++f.refs;
                return ok ? S_OK_HR : E_NOINTERFACE_HR;
            }
            if (!handler) {
                auto h = f.slots.find(slot);
                if (h == f.slots.end()) {
                    ADD_FAILURE() << "fake object slot " << slot << " has no handler";
                    return E_NOTIMPL_HR;
                }
                handler = h->second;
            }
        }
        return handler(m, args, n);
    }

    // ---- guest threads ------------------------------------------------------
    /// A guest thread: its own CPU state and Marshaler over the shared guest
    /// memory, running the export handler registered at @p entry.
    bool start_thread(GuestAddr entry, GuestAddr param) {
        std::string name;
        for (const auto& e : exports.entries) {
            auto addr = thunks.get_thunk_address("mfplat.dll", e.name, /*include_internal=*/true);
            if (addr.is_ok() && addr.value() == entry) { name = e.name; break; }
        }
        if (name.empty()) return false;
        std::lock_guard<std::mutex> lock(thread_mutex);
        const u32 slot = 1 + static_cast<u32>(threads.size());
        if (slot >= STACK_SLOTS) {
            ADD_FAILURE() << "fixture out of guest thread stacks";
            return false;
        }
        threads.emplace_back([this, name, param, slot] {
            {
                std::lock_guard<std::mutex> lock(thread_mutex);
                worker_ids.insert(std::this_thread::get_id());
            }
            cpu::CpuState c;
            init_cpu(c, slot);
            Marshaler tm(memory);
            tm.attach_cpu(c);
            place_args_on(c, {param});
            exports.entries[index.at(name)].handler(tm);
        });
        return true;
    }
    void join_threads() {
        std::vector<std::thread> t;
        {
            std::lock_guard<std::mutex> lock(thread_mutex);
            t.swap(threads);
        }
        for (auto& th : t) if (th.joinable()) th.join();
    }

    // ---- calling -----------------------------------------------------------
    void place_args_on(cpu::CpuState& c, const std::vector<u64>& args) {
        if (c.is_64bit()) {
            u64* regs[4] = {&c.gpr.rcx, &c.gpr.rdx, &c.gpr.r8, &c.gpr.r9};
            for (usize i = 0; i < args.size(); ++i) {
                if (i < 4) *regs[i] = args[i];
                else ASSERT_TRUE(memory.write_u64(c.gpr.rsp + 0x28 + (i - 4) * 8, args[i]).is_ok());
            }
        } else {
            for (usize i = 0; i < args.size(); ++i) {
                ASSERT_TRUE(memory.write_u32(c.gpr.rsp + 4 + i * 4, static_cast<u32>(args[i])).is_ok());
            }
        }
    }
    /// Append a 64-bit by-value argument: one slot on x64, low then high
    /// dword on x86.
    void push64(std::vector<u64>& args, u64 v) const {
        if (is64) { args.push_back(v); return; }
        args.push_back(v & 0xFFFFFFFFu);
        args.push_back(v >> 32);
    }
    u64 call_export(const std::string& name, const std::vector<u64>& args) {
        auto it = index.find(name);
        EXPECT_NE(it, index.end()) << name;
        if (it == index.end()) return 0xDEADBEEF;
        place_args_on(cpu, args);
        exports.entries[it->second].handler(marshaler);
        return is64 ? cpu.gpr.rax : (cpu.gpr.rax & 0xFFFFFFFFu);
    }
    /// Slot @p slot of the interface cell @p self through its vtable thunk.
    u64 method(MfIface iface, GuestAddr self, u32 slot, std::vector<u64> args = {}) {
        // The guest calls through the cell's vtable: check it points at the
        // registered thunk for this slot.
        const GuestAddr vtable = static_cast<GuestAddr>(rd_ptr(self));
        auto thunk = thunks.get_thunk_address("mfplat.dll", MfObjectTable::slot_thunk_name(iface, slot));
        EXPECT_TRUE(thunk.is_ok());
        if (thunk.is_ok()) EXPECT_EQ(rd_ptr(vtable + slot * ptr_size()), thunk.value()) << slot;
        args.insert(args.begin(), self);
        return call_export(MfObjectTable::slot_thunk_name(iface, slot), args);
    }
    u32 hr(MfIface iface, GuestAddr self, u32 slot, std::vector<u64> args = {}) {
        return static_cast<u32>(method(iface, self, slot, std::move(args)));
    }
    u32 add_ref(MfIface iface, GuestAddr self) { return hr(iface, self, 1); }
    u32 release(MfIface iface, GuestAddr self) { return hr(iface, self, 2); }
    /// QueryInterface; returns the HRESULT and the pointer written.
    std::pair<u32, GuestAddr> qi(MfIface iface, GuestAddr self, const MfGuid& iid) {
        const GuestAddr riid = put_guid(iid);
        const GuestAddr out = alloc(8);
        fill(out, 8, 0xCC);
        const u32 h = hr(iface, self, 0, {riid, out});
        return {h, static_cast<GuestAddr>(rd_ptr(out))};
    }

    // ---- guest memory helpers ---------------------------------------------------
    GuestAddr alloc(usize n, usize align = 16) {
        std::lock_guard<std::mutex> lock(alloc_mutex);
        data_next = (data_next + align - 1) & ~(GuestAddr{align} - 1);
        const GuestAddr p = data_next;
        data_next += n;
        EXPECT_LE(data_next, DATA + DATA_SIZE);
        return p;
    }
    GuestAddr out_ptr() {
        const GuestAddr p = alloc(8);
        fill(p, 8, 0xCC);
        return p;
    }
    GuestAddr put_guid(const MfGuid& g) {
        const GuestAddr at = alloc(16);
        EXPECT_TRUE(memory.write_bytes(at, reinterpret_cast<const Byte*>(&g), 16).is_ok());
        return at;
    }
    GuestAddr put_bytes(const std::vector<u8>& b) {
        const GuestAddr at = alloc(b.size() == 0 ? 1 : b.size());
        if (!b.empty()) EXPECT_TRUE(memory.write_bytes(at, b.data(), b.size()).is_ok());
        return at;
    }
    std::vector<u8> read_bytes(GuestAddr at, usize n) {
        std::vector<u8> b(n);
        if (n != 0) EXPECT_TRUE(memory.read_bytes(at, b.data(), n).is_ok());
        return b;
    }
    GuestAddr ptr_size() const { return is64 ? 8u : 4u; }
    u64 rd_ptr(GuestAddr at) { return marshaler.read_ptr(at).value(); }
    u32 rd32(GuestAddr at) { return memory.read_u32(at).value(); }
    u64 rd64(GuestAddr at) { return memory.read_u64(at).value(); }
    void fill(GuestAddr at, usize n, u8 v) {
        std::vector<Byte> b(n, v);
        ASSERT_TRUE(memory.write_bytes(at, b.data(), n).is_ok());
    }
    bool untouched_ptr(GuestAddr at) {
        return is64 ? rd64(at) == 0xCCCCCCCCCCCCCCCCull : rd32(at) == 0xCCCCCCCCu;
    }
    bool pending_av() const { return cpu.pending_raise.active && cpu.pending_raise.code == 0xC0000005u; }
    void clear_pending() { cpu.pending_raise.active = false; }

    bool is64{true};
    /// A fresh capsule registry per test (declared before mgr: it outlives it).
    capsule::Registry fixture_registry;
    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler marshaler{memory};
    ThunkRegistry thunks{THUNK_BASE};
    MfPlatManager mgr;
    DllExports exports;
    std::unordered_map<std::string, usize> index;
    usize baseline_objects{0};

    std::mutex alloc_mutex;
    GuestAddr data_next{DATA};
    GuestAddr task_next{TASK};
    std::set<GuestAddr> task_live;
    GuestAddr task_top{0};  ///< the newest task block, 0 once freed
    usize task_allocs{0};
    GuestAddr heap_next{HEAP};
    std::map<GuestAddr, u64> heap_live;

    std::mutex fake_mutex;
    /// Free-threaded marshalers the fake ole32 made / whose inner unknown
    /// went to 0 (services.create_free_threaded_marshaler).
    std::atomic<u32> ftm_created{0}, ftm_released{0};
    GuestAddr fake_next{FAKES};
    std::map<GuestAddr, FakeGuestObject> fakes;
    std::atomic<u32> mta_threads{0};
    std::set<std::thread::id> mta_ids;

    std::mutex event_mutex;
    std::condition_variable event_cv;
    u64 next_event{0x7000};
    std::map<u64, FakeEvent> events;
    std::map<std::thread::id, std::vector<std::function<void(Marshaler&)>>> messages;

    std::mutex thread_mutex;
    std::vector<std::thread> threads;
    std::set<std::thread::id> worker_ids;
};

} // namespace vitreo::winapi::mftest
