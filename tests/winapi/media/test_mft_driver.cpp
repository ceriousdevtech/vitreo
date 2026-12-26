// The host driver for synchronous and asynchronous MFTs (Learn "Asynchronous
// MFTs"), against a fake guest async MFT built on the real M1 event queue and
// attribute store.
#include "mf_platform_fixture.hpp"

#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mft_driver.hpp"

#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mft;

namespace {

constexpr u32 MF_E_NOTACCEPTING_HR = 0xC00D36B5u;
constexpr u32 MF_E_TRANSFORM_NEED_MORE_INPUT_HR = 0xC00D6D72u;

class MftDriverTest : public MfPlatformFixture {
protected:
    std::shared_ptr<MftDriver> attach(GuestAddr tf) {
        u32 h = 0;
        auto d = MftDriver::attach(mgr.runtime(), marshaler, tf, h);
        EXPECT_EQ(h, S_OK_HR);
        return d;
    }
    std::vector<u32> message_types(FakeTransformState& st) {
        std::lock_guard<std::mutex> lock(st.mu);
        std::vector<u32> t;
        for (const auto& [type, param] : st.messages) t.push_back(type);
        return t;
    }
    /// A guest thread's own CPU and Marshaler (tests that feed from a second thread).
    struct GuestThread {
        cpu::CpuState c;
        Marshaler m;
        GuestThread(MftDriverTest& f, u32 slot) : m(f.memory) {
            f.init_cpu(c, slot);
            m.attach_cpu(c);
        }
    };
};

TEST_P(MftDriverTest, SyncTransformPassThrough) {
    auto st = make_fake_transform(false);
    auto d = attach(st->tf);
    ASSERT_TRUE(d);
    EXPECT_FALSE(d->is_async());
    EXPECT_EQ(d->start(marshaler), S_OK_HR);
    EXPECT_EQ(message_types(*st), (std::vector<u32>{kMftMessageNotifyBeginStreaming, kMftMessageNotifyStartOfStream}));
    // No credits for a synchronous MFT: every call goes straight through.
    EXPECT_EQ(d->process_input(marshaler, 0, 0), S_OK_HR);
    EXPECT_EQ(d->process_input(marshaler, 0, 0), S_OK_HR);
    EXPECT_EQ(d->process_output(marshaler, 0, 1, alloc(64), alloc(4)), S_OK_HR);
    EXPECT_EQ(st->process_input.load(), 2u);
    EXPECT_EQ(st->process_output.load(), 1u);
    EXPECT_EQ(d->drain(marshaler, 10), S_OK_HR);
    EXPECT_EQ(message_types(*st).back(), kMftMessageCommandDrain);
    d->shutdown(marshaler);
    d->shutdown(marshaler);  // idempotent
    EXPECT_EQ(fake_refs(st->tf), 1u);
    EXPECT_EQ(d->process_input(marshaler, 0, 0), 0xC00D3E85u);  // MF_E_SHUTDOWN
}

TEST_P(MftDriverTest, AsyncUnlockAndNoEarlyNeedInput) {
    auto st = make_fake_transform(true);
    auto d = attach(st->tf);
    ASSERT_TRUE(d);
    EXPECT_TRUE(d->is_async());
    // Learn: the client unlocks with MF_TRANSFORM_ASYNC_UNLOCK = TRUE.
    auto store = mgr.table().find_as<MfAttributeObject>(st->store);
    EXPECT_EQ(store->attrs.get_u32(MF_TRANSFORM_ASYNC_UNLOCK).value_or(0), 1u);
    // No ProcessInput before a NeedInput, and the MFT is not called.
    EXPECT_EQ(d->process_input(marshaler, 0, 0), MF_E_NOTACCEPTING_HR);
    EXPECT_EQ(st->process_input.load(), 0u);
    EXPECT_EQ(d->start(marshaler), S_OK_HR);
    EXPECT_EQ(queue_mft_event(marshaler, *st, kMETransformNeedInput, 0), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return d->input_credits(0) == 1; }));
    EXPECT_EQ(d->process_input(marshaler, 0, 0), S_OK_HR);
    EXPECT_EQ(st->process_input.load(), 1u);
    EXPECT_EQ(st->locked_returns.load(), 0u);  // MF_E_TRANSFORM_ASYNC_LOCKED never reached the driver
    d->shutdown(marshaler);
}

TEST_P(MftDriverTest, InputCreditsPerStream) {
    auto st = make_fake_transform(true);
    auto d = attach(st->tf);
    ASSERT_EQ(d->start(marshaler), S_OK_HR);
    for (u32 s : {0u, 0u, 1u}) ASSERT_EQ(queue_mft_event(marshaler, *st, kMETransformNeedInput, s), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return d->input_credits(0) == 2 && d->input_credits(1) == 1; }));
    EXPECT_EQ(d->process_input(marshaler, 0, 0), S_OK_HR);
    EXPECT_EQ(d->process_input(marshaler, 0, 0), S_OK_HR);
    EXPECT_EQ(d->process_input(marshaler, 0, 0), MF_E_NOTACCEPTING_HR);
    EXPECT_EQ(st->process_input.load(), 2u);
    EXPECT_EQ(d->process_input(marshaler, 1, 0), S_OK_HR);
    EXPECT_EQ(d->process_input(marshaler, 2, 0), MF_E_NOTACCEPTING_HR);
    EXPECT_EQ(st->process_input.load(), 3u);
    d->shutdown(marshaler);
}

TEST_P(MftDriverTest, OutputCredits) {
    auto st = make_fake_transform(true);
    auto d = attach(st->tf);
    ASSERT_EQ(d->start(marshaler), S_OK_HR);
    EXPECT_EQ(d->process_output(marshaler, 0, 1, alloc(64), alloc(4)), MF_E_TRANSFORM_NEED_MORE_INPUT_HR);
    ASSERT_EQ(queue_mft_event(marshaler, *st, kMETransformHaveOutput), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return d->output_credits() == 1; }));
    EXPECT_EQ(d->process_output(marshaler, 0, 1, alloc(64), alloc(4)), S_OK_HR);
    EXPECT_EQ(d->process_output(marshaler, 0, 1, alloc(64), alloc(4)), MF_E_TRANSFORM_NEED_MORE_INPUT_HR);
    EXPECT_EQ(st->process_output.load(), 1u);
    d->shutdown(marshaler);
}

TEST_P(MftDriverTest, DrainWaitsForDrainCompleteThenRestarts) {
    auto st = make_fake_transform(true);
    st->on_message = [&](Marshaler& m, u32 type, u64) {
        if (type == kMftMessageCommandDrain) {
            (void)queue_mft_event(m, *st, kMETransformHaveOutput);
            (void)queue_mft_event(m, *st, kMETransformDrainComplete);
        }
    };
    auto d = attach(st->tf);
    ASSERT_EQ(d->start(marshaler), S_OK_HR);
    ASSERT_EQ(queue_mft_event(marshaler, *st, kMETransformNeedInput), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return d->input_credits(0) == 1; }));
    EXPECT_EQ(d->drain(marshaler, 2000), S_OK_HR);
    auto types = message_types(*st);
    ASSERT_GE(types.size(), 4u);
    EXPECT_EQ(types[types.size() - 2], kMftMessageCommandDrain);
    EXPECT_EQ(types.back(), kMftMessageNotifyStartOfStream);
    EXPECT_EQ(d->output_credits(), 1u);   // the HaveOutput before DrainComplete
    EXPECT_EQ(d->input_credits(0), 0u);   // no NeedInput carried across the drain
    d->shutdown(marshaler);
}

TEST_P(MftDriverTest, DrainTimesOut) {
    auto st = make_fake_transform(true);
    auto d = attach(st->tf);
    ASSERT_EQ(d->start(marshaler), S_OK_HR);
    EXPECT_EQ(d->drain(marshaler, 50), 0x800705B4u);  // HRESULT_FROM_WIN32(ERROR_TIMEOUT)
    EXPECT_EQ(message_types(*st).back(), kMftMessageCommandDrain);
    d->shutdown(marshaler);
}

TEST_P(MftDriverTest, FlushZeroesCredits) {
    auto st = make_fake_transform(true);
    auto d = attach(st->tf);
    ASSERT_EQ(d->start(marshaler), S_OK_HR);
    ASSERT_EQ(queue_mft_event(marshaler, *st, kMETransformNeedInput), S_OK_HR);
    ASSERT_EQ(queue_mft_event(marshaler, *st, kMETransformHaveOutput), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return d->input_credits(0) == 1 && d->output_credits() == 1; }));
    EXPECT_EQ(d->flush(marshaler), S_OK_HR);
    EXPECT_EQ(d->input_credits(0), 0u);
    EXPECT_EQ(d->output_credits(), 0u);
    auto types = message_types(*st);
    EXPECT_EQ(types[types.size() - 2], kMftMessageCommandFlush);
    EXPECT_EQ(types.back(), kMftMessageNotifyStartOfStream);
    d->shutdown(marshaler);
}

TEST_P(MftDriverTest, MarkerCarriesContext) {
    auto st = make_fake_transform(true);
    st->on_message = [&](Marshaler& m, u32 type, u64 param) {
        if (type == kMftMessageCommandMarker) (void)queue_mft_event(m, *st, kMETransformMarker, 0, param);
    };
    auto d = attach(st->tf);
    std::mutex mu;
    std::vector<MftDriverEvent> seen;
    d->set_listener([&](const MftDriverEvent& e) {
        std::lock_guard<std::mutex> lock(mu);
        seen.push_back(e);
    });
    ASSERT_EQ(d->start(marshaler), S_OK_HR);
    EXPECT_EQ(d->marker(marshaler, 0x1234), S_OK_HR);
    ASSERT_TRUE(eventually([&] {
        std::lock_guard<std::mutex> lock(mu);
        return !seen.empty();
    }));
    std::lock_guard<std::mutex> lock(mu);
    EXPECT_EQ(seen[0].kind, MftDriverEvent::Marker);
    EXPECT_EQ(seen[0].context, 0x1234u);
    {
        std::lock_guard<std::mutex> l2(st->mu);
        EXPECT_EQ(st->messages.back().second, 0x1234u);
    }
    d->shutdown(marshaler);
}

TEST_P(MftDriverTest, EndOfStreamZeroesInputCredits) {
    auto st = make_fake_transform(true);
    auto d = attach(st->tf);
    ASSERT_EQ(d->start(marshaler), S_OK_HR);
    for (u32 s : {0u, 0u, 1u}) ASSERT_EQ(queue_mft_event(marshaler, *st, kMETransformNeedInput, s), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return d->input_credits(0) == 2 && d->input_credits(1) == 1; }));
    EXPECT_EQ(d->end_of_stream(marshaler, 0), S_OK_HR);
    EXPECT_EQ(d->input_credits(0), 0u);
    EXPECT_EQ(d->input_credits(1), 1u);
    {
        std::lock_guard<std::mutex> lock(st->mu);
        EXPECT_EQ(st->messages.back(), (std::pair<u32, u64>{kMftMessageNotifyEndOfStream, 0}));
    }
    d->shutdown(marshaler);
}

TEST_P(MftDriverTest, InvokeRunsOnGuestThread) {
    auto st = make_fake_transform(true);
    auto d = attach(st->tf);
    std::atomic<bool> on_worker{false}, called{false};
    d->set_listener([&](const MftDriverEvent&) {
        on_worker = is_guest_worker(std::this_thread::get_id());
        called = true;
    });
    ASSERT_EQ(d->start(marshaler), S_OK_HR);
    ASSERT_EQ(queue_mft_event(marshaler, *st, kMETransformNeedInput), S_OK_HR);
    ASSERT_TRUE(eventually([&] { return called.load(); }));
    EXPECT_TRUE(on_worker.load());
    EXPECT_TRUE(d->wait_for_work(0));
    d->shutdown(marshaler);
}

TEST_P(MftDriverTest, ShutdownWithPendingBeginGetEvent) {
    auto st = make_fake_transform(true);
    const u32 tf0 = fake_refs(st->tf), gen0 = fake_refs(st->gen), sd0 = fake_refs(st->sd);
    auto d = attach(st->tf);
    ASSERT_EQ(d->start(marshaler), S_OK_HR);  // BeginGetEvent pending
    d->shutdown(marshaler);
    EXPECT_EQ(st->shutdown_calls.load(), 1u);
    EXPECT_EQ(st->status_calls.load(), 0u);
    EXPECT_EQ(fake_refs(st->tf), tf0);
    EXPECT_EQ(fake_refs(st->gen), gen0);
    EXPECT_EQ(fake_refs(st->sd), sd0);
    // The queue is shut: a later event reaches nobody and nothing re-arms.
    EXPECT_NE(queue_mft_event(marshaler, *st, kMETransformNeedInput), S_OK_HR);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(d->events_seen(), 0u);
    d.reset();
}

TEST_P(MftDriverTest, AttachRefusesAnAsyncMftWithoutItsInterfaces) {
    auto st = make_fake_transform(true);
    // An async MFT without IMFShutdown: E_NOINTERFACE, nothing kept.
    fake(st->tf).slots[0] = [this, st](Marshaler& m, const u64* a, usize) -> u32 {
        MfGuid iid;
        (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), iid);
        GuestAddr target = iid == IID_IMFMediaEventGenerator ? st->gen : 0;
        (void)m.write_ptr(static_cast<GuestAddr>(a[2]), target);
        if (!target) return E_NOINTERFACE_HR;
        std::lock_guard<std::mutex> lock(fake_mutex);
        ++fakes.at(target).refs;
        return S_OK_HR;
    };
    const u32 tf0 = fake_refs(st->tf), gen0 = fake_refs(st->gen);
    u32 h = 0;
    EXPECT_FALSE(MftDriver::attach(mgr.runtime(), marshaler, st->tf, h));
    EXPECT_EQ(h, E_NOINTERFACE_HR);
    EXPECT_EQ(fake_refs(st->tf), tf0);
    EXPECT_EQ(fake_refs(st->gen), gen0);
}

TEST_P(MftDriverTest, ConcurrentInputAndEvents) {
    constexpr u32 kEvents = 1000;
    auto st = make_fake_transform(true);
    auto d = attach(st->tf);
    ASSERT_EQ(d->start(marshaler), S_OK_HR);
    std::atomic<u32> consumed{0};
    std::atomic<bool> done{false};
    std::thread producer([&] {
        GuestThread t(*this, 40);
        for (u32 i = 0; i < kEvents; ++i) EXPECT_EQ(queue_mft_event(t.m, *st, kMETransformNeedInput, 0), S_OK_HR);
    });
    std::thread feeder([&] {
        GuestThread t(*this, 41);
        while (!done.load()) {
            if (d->process_input(t.m, 0, 0) == S_OK_HR) consumed.fetch_add(1);
            else std::this_thread::yield();
        }
    });
    producer.join();
    ASSERT_TRUE(eventually([&] { return d->events_seen() == kEvents; }, 20000));
    done = true;
    feeder.join();
    EXPECT_EQ(d->input_credits(0) + consumed.load(), kEvents);
    EXPECT_EQ(st->process_input.load(), consumed.load());
    d->shutdown(marshaler);
}

// Learn MFT_MESSAGE_SET_D3D_MANAGER: ulParam is the IDirect3DDeviceManager9 /
// IMFDXGIDeviceManager pointer (or 0 to clear); the MFT, not the client,
// takes its reference. Every MFT_MESSAGE_TYPE reaches ProcessMessage as given.
TEST_P(MftDriverTest, ProcessMessagePassThroughIncludingSetD3DManager) {
    auto st = make_fake_transform(false);
    auto d = attach(st->tf);
    ASSERT_TRUE(d);
    const GuestAddr manager = make_fake();
    const u32 refs0 = fake_refs(manager);
    EXPECT_EQ(d->set_d3d_manager(marshaler, manager), S_OK_HR);
    EXPECT_EQ(d->set_d3d_manager(marshaler, 0), S_OK_HR);
    EXPECT_EQ(d->notify_end_streaming(marshaler), S_OK_HR);
    EXPECT_EQ(fake_refs(manager), refs0);  // the driver neither AddRefs nor Releases it
    const std::vector<std::pair<u32, u64>> more = {
        {kMftMessageDropSamples, 0},
        {kMftMessageCommandTick, 0x123456789ull},
        {kMftMessageNotifyReleaseResources, 0},
        {kMftMessageNotifyReacquireResources, 0},
        {kMftMessageNotifyEvent, 0x4321},
        {kMftMessageCommandSetOutputStreamState, 0x55},
        {kMftMessageCommandFlushOutputStream, 0x66},
    };
    for (const auto& [type, param] : more) EXPECT_EQ(d->process_message(marshaler, type, param), S_OK_HR);
    std::vector<std::pair<u32, u64>> want = {
        {kMftMessageSetD3DManager, manager}, {kMftMessageSetD3DManager, 0}, {kMftMessageNotifyEndStreaming, 0}};
    for (auto [type, param] : more) want.emplace_back(type, is64 ? param : (param & 0xFFFFFFFFu));  // ULONG_PTR
    {
        std::lock_guard<std::mutex> lock(st->mu);
        EXPECT_EQ(st->messages, want);
    }
    d->shutdown(marshaler);
    EXPECT_EQ(d->set_d3d_manager(marshaler, manager), 0xC00D3E85u);  // MF_E_SHUTDOWN, the MFT not called
    std::lock_guard<std::mutex> lock(st->mu);
    EXPECT_EQ(st->messages.size(), want.size());
}

// Shutdown() on one thread while Invoke runs EndGetEvent on
// the queue's guest thread, with the driver holding the last reference on
// every interface. The generator must stay alive for the whole call, and
// every reference must still be released once the call is done.
TEST_P(MftDriverTest, ShutdownWhileInvokeIsInEndGetEvent) {
    constexpr int kRounds = 25;
    for (int round = 0; round < kRounds; ++round) {
        auto st = make_fake_transform(true);
        auto d = attach(st->tf);
        ASSERT_TRUE(d);
        std::atomic<bool> in_end{false}, shut_done{false};
        std::atomic<u32> freed_during_call{0};
        auto& gen = fake(st->gen);
        auto original = gen.slots[5];
        gen.slots[5] = [&, original](Marshaler& m, const u64* a, usize k) -> u32 {  // EndGetEvent
            in_end = true;
            (void)eventually([&] { return shut_done.load(); }, 500);
            if (fake_refs(st->gen) == 0) freed_during_call.fetch_add(1);
            const u32 hr = original(m, a, k);
            if (fake_refs(st->gen) == 0) freed_during_call.fetch_add(1);
            return hr;
        };
        ASSERT_EQ(d->start(marshaler), S_OK_HR);  // BeginGetEvent pending
        // Only the driver holds the MFT now (the app released its references).
        for (GuestAddr p : {st->tf, st->gen, st->sd}) (void)mgr.runtime().release(marshaler, p);
        std::thread stopper([&] {
            GuestThread t(*this, 42);
            ASSERT_TRUE(eventually([&] { return in_end.load(); }));
            d->shutdown(t.m);
            shut_done = true;
        });
        ASSERT_EQ(queue_mft_event(marshaler, *st, kMETransformNeedInput), S_OK_HR);  // Invoke on the queue's thread
        stopper.join();
        // The in-flight Invoke releases what shutdown() left for it.
        EXPECT_TRUE(eventually([&] {
            return fake_refs(st->tf) == 0 && fake_refs(st->gen) == 0 && fake_refs(st->sd) == 0;
        })) << "round " << round << " refs " << fake_refs(st->tf) << "/" << fake_refs(st->gen) << "/"
            << fake_refs(st->sd);
        EXPECT_EQ(freed_during_call.load(), 0u) << "round " << round;
        for (GuestAddr p : {st->tf, st->gen, st->sd}) EXPECT_EQ(fake_calls_after_free(p), 0u) << "round " << round;
        EXPECT_EQ(st->shutdown_calls.load(), 1u);
        d.reset();
    }
}

INSTANTIATE_TEST_SUITE_P(Bits, MftDriverTest, ::testing::Bool(), bits_name);

} // namespace
