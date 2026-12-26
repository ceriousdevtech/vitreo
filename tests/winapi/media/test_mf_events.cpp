// IMFMediaEvent and IMFMediaEventQueue, replaying
// mf_core_probe{64,32}.expected ("IMFMediaEvent", "IMFMediaEventQueue";
// tools/oracle_probe/mf_core_probe.c). Every wait is bounded.
#include "mf_platform_fixture.hpp"
#include "mf_oracle_replay.hpp"

#include <cstdio>
#include <winapi/media/media_iids.hpp>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

constexpr MfGuid IID_IMFAsyncCallback = kIID_IMFAsyncCallback;
constexpr u32 E_FAIL_HR = 0x80004005u;
// mfobjects.h MediaEventType values the probe uses.
constexpr std::pair<const char*, u32> kTypes[] = {
    {"MEUnknown", 0}, {"MEError", 1}, {"MENewStream", 205}, {"MEMediaSample", 215}, {"MEEndOfStream", 214},
    {"MESessionStarted", 103}, {"METransformNeedInput", 601}};
constexpr u32 MEStreamStarted = 202;

enum : u32 { GetEvent = 3, BeginGetEvent, EndGetEvent, QueueEvent, QueueEventParamVar, QueueEventParamUnk, Shutdown };

class MfEventsTest : public MfPlatformFixture {
protected:
    Recording rec() const { return Recording::load("mf_core_probe", is64 ? 64 : 32); }
    std::string hex8(u32 v) { char b[16]; std::snprintf(b, sizeof b, "%08x", v); return b; }
    const char* name_of(u32 t) {
        for (const auto& [n, v] : kTypes) if (v == t) return n;
        return t == MEStreamStarted ? "MEStreamStarted" : "?";
    }
    GuestAddr pv(u16 vt, u64 payload) {
        const GuestAddr p = alloc(24);
        fill(p, 24, 0);
        (void)memory.write_u16(p, vt);
        (void)memory.write_u64(p + 8, payload);
        return p;
    }
    GuestAddr event(u32 type, u32 status, GuestAddr value) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.events().create_event(marshaler, type, put_guid(MfGuid{}), status, value, out), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    u32 type_of(GuestAddr e) {
        const GuestAddr p = alloc(4);
        EXPECT_EQ(hr(MfIface::MediaEvent, e, 33, {p}), S_OK_HR);
        return rd32(p);
    }
    GuestAddr make_queue() {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.events().create_queue(marshaler, out), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
};

TEST_P(MfEventsTest, EveryCreateRowMatches) {
    const Recording r = rec();
    for (const auto& [tname, t] : kTypes) {
        for (int v = 0; v < 3; ++v) {
            const GuestAddr unk = v == 1 ? make_fake() : 0;
            const GuestAddr value = v == 0 ? pv(kVtEmpty, 0) : v == 1 ? pv(kVtUnknown, unk) : pv(kVtI8, 4242);
            const GuestAddr e = event(t, v == 0 ? E_FAIL_HR : S_OK_HR, value);
            const GuestAddr pt = alloc(4), pg = alloc(16), ps = alloc(4), out = alloc(24);
            (void)hr(MfIface::MediaEvent, e, 33, {pt});
            (void)hr(MfIface::MediaEvent, e, 34, {pg});
            (void)hr(MfIface::MediaEvent, e, 35, {ps});
            const u32 gv = hr(MfIface::MediaEvent, e, 36, {out});
            const u16 vt = memory.read_u16(out).value();
            const char* vtn = vt == kVtEmpty ? "VT_EMPTY" : vt == kVtUnknown ? "VT_UNKNOWN" : vt == kVtI8 ? "VT_I8" : "?";
            const char* vin = v == 0 ? "VT_EMPTY" : v == 1 ? "VT_UNKNOWN" : "VT_I8";
            std::string tail;
            if (vt == kVtUnknown) tail = rd_ptr(out + 8) == unk ? " same" : " other";
            if (vt == kVtI8) tail = rd64(out + 8) == 4242 ? " 4242" : " changed";
            const bool ext_null = read_bytes(pg, 16) == std::vector<u8>(16, 0);
            const std::string got = std::string("type=") + name_of(rd32(pt)) + " ext=" + (ext_null ? "GUID_NULL" : "?") +
                                    " status=" + hex8(rd32(ps)) + " getvalue=" + hex8(gv) + " vt=" + vtn + tail;
            const Row row = r.row(std::string("MFCreateMediaEvent(") + tname + ", " + vin + ")");
            EXPECT_EQ(got, row.rest) << tname << " " << vin;
            if (vt == kVtUnknown) (void)fake_call(marshaler, unk, 2, std::vector<u64>{unk}.data(), 1);  // PropVariantClear
            if (v == 1 && t == 0) EXPECT_EQ(std::to_string(fake_refs(unk)), r.row("event holds unknown: refcount").rest);
            EXPECT_EQ(release(MfIface::MediaEvent, e), 0u);
            if (v == 1) EXPECT_EQ(fake_refs(unk), 1u);
        }
    }
    const GuestAddr out = out_ptr();
    EXPECT_EQ(mgr.events().create_event(marshaler, 1, put_guid(MfGuid{}), E_FAIL_HR, 0, out), r.row("MFCreateMediaEvent(NULL pvValue)").hr);
    const GuestAddr e = static_cast<GuestAddr>(rd_ptr(out));
    const GuestAddr p = alloc(24);
    fill(p, 24, 0xCC);
    EXPECT_EQ(hr(MfIface::MediaEvent, e, 36, {p}), r.row("GetValue after NULL pvValue vt").hr);
    EXPECT_EQ(std::to_string(memory.read_u16(p).value()), r.row("GetValue after NULL pvValue vt").rest);
    EXPECT_EQ(hr(MfIface::MediaEvent, e, 36, {0}), r.row("GetValue(NULL)").hr);
    auto [hq, pq] = qi(MfIface::MediaEvent, e, MfObjectTable::iid(MfIface::Attributes));
    EXPECT_EQ(hq, r.row("event QI IID_IMFAttributes").hr);
    EXPECT_EQ(pq, e);
    (void)release(MfIface::MediaEvent, e);
    EXPECT_EQ(release(MfIface::MediaEvent, e), 0u);
    EXPECT_EQ(mgr.events().create_event(marshaler, 1, 0, 0, 0, 0), r.row("MFCreateMediaEvent(NULL out)").hr);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfEventsTest, QueueMatchesRecording) {
    const Recording r = rec();
    const GuestAddr q = make_queue();
    GuestAddr out = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, GetEvent, {1, out}), r.row("GetEvent(NO_WAIT) empty").hr);
    EXPECT_TRUE(untouched_ptr(out));
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, QueueEventParamVar, {214, put_guid(MfGuid{}), 0, pv(kVtI8, 1)}),
              r.row("QueueEventParamVar(MEEndOfStream)").hr);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, QueueEventParamUnk, {1, put_guid(MfGuid{}), E_FAIL_HR, 0}),
              r.row("QueueEventParamUnk(MEError, NULL unk)").hr);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, QueueEvent, {0}), r.row("QueueEvent(NULL)").hr);
    const GuestAddr ms = event(215, 0, 0);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, QueueEvent, {ms}), r.row("QueueEvent(MEMediaSample)").hr);
    (void)release(MfIface::MediaEvent, ms);
    for (int i = 0; i < 4; ++i) {
        out = out_ptr();
        const u32 h = hr(MfIface::MediaEventQueue, q, GetEvent, {i == 0 ? 0u : 1u, out});
        const GuestAddr e = static_cast<GuestAddr>(rd_ptr(out));
        const Row row = r.row("GetEvent #" + std::to_string(i + 1) + " (FIFO)");
        EXPECT_EQ(h, row.hr);
        EXPECT_EQ(e == 0 ? std::string("null-event") : std::string(name_of(type_of(e))), row.rest);
        if (e) EXPECT_EQ(release(MfIface::MediaEvent, e), 0u);
    }
    // BeginGetEvent subscriber rules and the Invoke.
    std::atomic<int> invoked{0};
    std::atomic<bool> on_worker{true};
    std::atomic<u32> end_hr{0}, end_type{0};
    const GuestAddr cb = make_fake({IID_IMFAsyncCallback});
    const GuestAddr cb2 = make_fake({IID_IMFAsyncCallback});
    fake(cb).slots[4] = [&](Marshaler& m, const u64* a, usize) {
        if (!is_guest_worker(std::this_thread::get_id())) on_worker = false;
        {
            std::lock_guard<std::mutex> lock(fake_mutex);
            if (mta_ids.count(std::this_thread::get_id()) == 0) on_worker = false;
        }
        // EndGetEvent from inside Invoke, on this worker thread's CPU.
        auto queue = mgr.table().find(q);
        const GuestAddr pe = 0x01000000 + 0x3F0000;  // worker scratch inside DATA, past the test bump
        (void)m.write_u64(pe, 0);
        cpu::CpuState* c = m.cpu();
        const bool is64_ = m.cpu_is_64bit();
        if (is64_) { c->gpr.rcx = q; c->gpr.rdx = a[1]; c->gpr.r8 = pe; }
        else {
            (void)m.write_u32(static_cast<GuestAddr>(c->gpr.rsp) + 4, static_cast<u32>(q));
            (void)m.write_u32(static_cast<GuestAddr>(c->gpr.rsp) + 8, static_cast<u32>(a[1]));
            (void)m.write_u32(static_cast<GuestAddr>(c->gpr.rsp) + 12, static_cast<u32>(pe));
        }
        end_hr = static_cast<u32>(queue->object->call(MfIface::MediaEventQueue, EndGetEvent, m));
        const GuestAddr ev = static_cast<GuestAddr>(m.read_ptr(pe).value_or(0));
        if (auto eo = mgr.table().find_as<MfMediaEventObject>(ev)) {
            end_type = eo->type();
            (void)mgr.table().release(m, ev);
        }
        ++invoked;
        return S_OK_HR;
    };
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, BeginGetEvent, {cb, 0}), r.row("BeginGetEvent").hr);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, BeginGetEvent, {cb, 0}), r.row("BeginGetEvent again same callback").hr);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, BeginGetEvent, {cb2, 0}), r.row("BeginGetEvent again other callback").hr);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, GetEvent, {1, out_ptr()}), r.row("GetEvent(NO_WAIT) while BeginGetEvent pending").hr);
    EXPECT_EQ(std::to_string(invoked.load()), r.row("invoked before queue").rest);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, QueueEventParamVar, {MEStreamStarted, put_guid(MfGuid{}), 0, 0}), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return invoked.load() == 1; }));
    EXPECT_EQ("invoked=1 thread=" + std::string(on_worker ? "different" : "same") + " apartment=APTTYPE_MTA end=" +
                  hex8(end_hr) + " type=" + name_of(end_type),
              r.fact("BeginGetEvent invoke: "));
    {
        const GuestAddr ro = out_ptr();
        ASSERT_EQ(mgr.async().create_result(marshaler, 0, cb, 0, ro), S_OK_HR);
        const GuestAddr foreign = static_cast<GuestAddr>(rd_ptr(ro));
        EXPECT_EQ(hr(MfIface::MediaEventQueue, q, EndGetEvent, {foreign, out_ptr()}), r.row("EndGetEvent(foreign result)").hr);
        (void)release(MfIface::AsyncResult, foreign);
    }
    invoked = 0;
    const u32 cb_refs = fake_refs(cb);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, BeginGetEvent, {cb, 0}), r.row("BeginGetEvent before Shutdown").hr);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, Shutdown), r.row("Shutdown").hr);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ("invoked=" + std::to_string(invoked.load()) + " end=00000000", r.fact("pending BeginGetEvent at Shutdown: "));
    EXPECT_EQ(fake_refs(cb), cb_refs);  // the dropped subscription let go of the callback
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, GetEvent, {1, out_ptr()}), r.row("after Shutdown GetEvent(NO_WAIT)").hr);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, GetEvent, {0, out_ptr()}), r.row("after Shutdown GetEvent(0)").hr);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, BeginGetEvent, {cb, 0}), r.row("after Shutdown BeginGetEvent").hr);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, QueueEventParamVar, {1, put_guid(MfGuid{}), 0, 0}), r.row("after Shutdown QueueEventParamVar").hr);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, QueueEventParamUnk, {1, put_guid(MfGuid{}), 0, 0}), r.row("after Shutdown QueueEventParamUnk").hr);
    const GuestAddr late = event(1, 0, 0);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, QueueEvent, {late}), r.row("after Shutdown QueueEvent").hr);
    (void)release(MfIface::MediaEvent, late);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, Shutdown), r.row("Shutdown twice").hr);
    EXPECT_EQ(std::to_string(release(MfIface::MediaEventQueue, q)), r.row("queue final Release").rest);
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == baseline_objects; }));
    EXPECT_EQ(fake_refs(cb), 1u);
}

TEST_P(MfEventsTest, ShutdownWakesBlockedGetEvent) {
    const GuestAddr q = make_queue();
    auto queue = mgr.table().find(q);
    std::atomic<u32> got{0};
    std::thread waiter([&] {
        cpu::CpuState c;
        init_cpu(c, STACK_SLOTS - 1);
        Marshaler m(memory);
        m.attach_cpu(c);
        const GuestAddr pe = 0x01000000 + 0x3F8000;
        if (c.is_64bit()) { c.gpr.rcx = q; c.gpr.rdx = 0; c.gpr.r8 = pe; }
        else {
            (void)m.write_u32(static_cast<GuestAddr>(c.gpr.rsp) + 4, static_cast<u32>(q));
            (void)m.write_u32(static_cast<GuestAddr>(c.gpr.rsp) + 8, 0);
            (void)m.write_u32(static_cast<GuestAddr>(c.gpr.rsp) + 12, static_cast<u32>(pe));
        }
        got = static_cast<u32>(queue->object->call(MfIface::MediaEventQueue, GetEvent, m));  // blocks
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(got.load(), 0u);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, Shutdown), S_OK_HR);
    EXPECT_TRUE(eventually([&] { return got.load() == 0xC00D3E85u; }, 1000));  // MF_E_SHUTDOWN
    waiter.join();
    EXPECT_EQ(release(MfIface::MediaEventQueue, q), 0u);
}

TEST_P(MfEventsTest, GetEventZeroReturnsEventQueuedFromOtherThread) {
    const GuestAddr q = make_queue();
    const GuestAddr ev = event(214, 0, 0);
    std::thread producer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        cpu::CpuState c;
        init_cpu(c, STACK_SLOTS - 2);
        Marshaler m(memory);
        m.attach_cpu(c);
        auto qo = mgr.table().find_as<MfEventQueueObject>(q);
        (void)qo->queue_event(m, ev);
    });
    const GuestAddr out = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, GetEvent, {0, out}), S_OK_HR);
    producer.join();
    EXPECT_EQ(rd_ptr(out), ev);
    (void)release(MfIface::MediaEvent, ev);
    EXPECT_EQ(release(MfIface::MediaEvent, ev), 0u);
    EXPECT_EQ(release(MfIface::MediaEventQueue, q), 0u);
}

TEST_P(MfEventsTest, ShutdownWithPendingBeginReleasesCallbackAndState) {
    const GuestAddr q = make_queue();
    const GuestAddr cb = make_fake({IID_IMFAsyncCallback}), state = make_fake();
    ASSERT_EQ(hr(MfIface::MediaEventQueue, q, BeginGetEvent, {cb, state}), S_OK_HR);
    EXPECT_EQ(fake_refs(cb), 2u);
    EXPECT_EQ(fake_refs(state), 2u);
    const GuestAddr ev = event(1, 0, 0);
    // Queued events are released at Shutdown too: queue one with no subscriber.
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, Shutdown), S_OK_HR);
    EXPECT_EQ(fake_refs(cb), 1u);
    EXPECT_EQ(fake_refs(state), 1u);
    const GuestAddr q2 = make_queue();
    ASSERT_EQ(hr(MfIface::MediaEventQueue, q2, QueueEvent, {ev}), S_OK_HR);
    EXPECT_EQ(release(MfIface::MediaEvent, ev), 1u);
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q2, Shutdown), S_OK_HR);
    EXPECT_FALSE(mgr.table().find(ev).has_value());
    EXPECT_EQ(release(MfIface::MediaEventQueue, q), 0u);
    EXPECT_EQ(release(MfIface::MediaEventQueue, q2), 0u);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

INSTANTIATE_TEST_SUITE_P(, MfEventsTest, ::testing::Bool(), bits_name);

} // namespace
