// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_d3d12_fence_wait.cpp
/// @brief Blocking fence waits with a NULL event, against Metal timelines.
///
/// Learn (ID3D12Fence::SetEventOnCompletion, ID3D12Device1::
/// SetEventOnMultipleFenceCompletion): with a NULL event the call "will not
/// return until the specified fence value(s) have been reached". There is
/// no timeout, so every test here is a wake that must not be lost: a signal
/// from another thread, a Signal that lowers the fence (a new backend
/// timeline) and raises it again, and device removal, after which the fence
/// reads UINT64_MAX (Learn, ID3D12Fence::GetCompletedValue). Each blocked
/// call runs on its own thread with a 30 s watchdog that releases it and
/// fails the test, so a lost wake fails instead of hanging the suite.

#include "winapi/graphics/d3d12/d3d12.hpp"
#include "winapi/graphics/d3d12/d3d12_internal.hpp"
#include "winapi/graphics/common/gpu_event_signaler.hpp"
#include "winapi/graphics/common/gpu_fence_wait.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "core/memory/guest_memory.hpp"
#include "graphics/metal/metal_device.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi {
namespace {

using namespace d3d12;
using namespace std::chrono_literals;

constexpr GuestAddr kRegion = 0x100000;
constexpr usize kSlotBytes = 0x10000;
constexpr usize kSlots = 6;
constexpr auto kWatchdog = 30s;
/// A wait whose Signal is blocked behind it: the deadlock fails here.
constexpr auto kHeldWatchdog = 10s;
/// A woken (or never blocked) wait returns within this.
constexpr auto kPrompt = 1s;
constexpr u32 kSOk = 0;
constexpr GuestAddr kDestructionCallback = 0x6F000000;
constexpr u64 kCallbackData = 0x1234;

/// One calling thread's registers and scratch memory.
struct Frame {
    cpu::CpuState cpu;
    GuestAddr base{0};
    [[nodiscard]] GuestAddr stack() const { return base + kSlotBytes - 0x1000; }
    [[nodiscard]] GuestAddr iid() const { return base + 0x100; }
    [[nodiscard]] GuestAddr out() const { return base + 0x200; }
    [[nodiscard]] GuestAddr fences() const { return base + 0x400; }
    [[nodiscard]] GuestAddr values() const { return base + 0x500; }
};

/// The exports and vtables of one D3D12Manager, x64 or x86, callable from
/// any thread with its own Frame (the maps are read-only once built).
class Harness {
public:
    explicit Harness(bool is_64bit) : m_is_64bit(is_64bit) {
        EXPECT_TRUE(memory.map_region(kRegion, kSlotBytes * kSlots,
                                      MemoryProtection::ReadWrite).is_ok());
        manager = std::make_unique<D3D12Manager>(
            memory, is_64bit, ::vitreo::graphics::MetalDevice::instance());
        exports = create_d3d12_thunks(*manager);
        for (const auto& entry : exports.entries) by_name[entry.name] = &entry;
        D3D12Manager::MethodThunks thunks{};
        GuestAddr next = 0x70000000;
        const auto fill = [&](const char* interface_name, auto& table) {
            for (usize slot = 0; slot < table.size(); ++slot) {
                table[slot] = next;
                by_thunk[next] = d3d12_method_export_name(interface_name, slot);
                next += 0x10;
            }
        };
        for (usize table = 0; table < INTERFACE_TABLE_COUNT; ++table) {
            thunks.tables[table].resize(INTERFACE_TABLES[table].method_count);
            fill(INTERFACE_TABLES[table].export_name, thunks.tables[table]);
        }
        fill("Blob", thunks.blob);
        fill("RootSignatureDeserializer", thunks.root_signature_deserializer);
        fill("VersionedRootSignatureDeserializer",
             thunks.versioned_root_signature_deserializer);
        manager->set_method_thunks(thunks);
    }

    struct Arg {
        u64 value;
        bool wide{false};
    };
    [[nodiscard]] static Arg wide(u64 v) { return {v, true}; }

    [[nodiscard]] Frame frame(usize slot) const {
        Frame f;
        f.base = kRegion + slot * kSlotBytes;
        f.cpu.mode = m_is_64bit ? cpu::CpuMode::Long : cpu::CpuMode::Protected;
        return f;
    }

    [[nodiscard]] u64 read_ptr(GuestAddr at) const {
        return m_is_64bit ? memory.read_u64(at).value()
                          : memory.read_u32(at).value();
    }
    void write_ptr(GuestAddr at, u64 value) {
        EXPECT_TRUE((m_is_64bit ? memory.write_u64(at, value)
                                : memory.write_u32(at, static_cast<u32>(value)))
                        .is_ok());
    }

    /// stdcall on x86 (a UINT64 is two slots), the Microsoft x64 convention
    /// otherwise. A UINT64 return is EDX:EAX on x86.
    u64 call(Frame& f, const std::string& name, const std::vector<Arg>& args,
             bool wide_return = false) {
        const auto found = by_name.find(name);
        EXPECT_NE(found, by_name.end()) << name;
        if (found == by_name.end()) return ~0ull;
        f.cpu.gpr.rsp = f.stack();
        f.cpu.gpr.rax = 0xCCCCCCCCCCCCCCCCull;
        f.cpu.gpr.rdx = 0xDDDDDDDDDDDDDDDDull;
        if (m_is_64bit) {
            u64* regs[] = {&f.cpu.gpr.rcx, &f.cpu.gpr.rdx, &f.cpu.gpr.r8,
                           &f.cpu.gpr.r9};
            for (usize i = 0; i < args.size(); ++i) {
                if (i < 4) {
                    *regs[i] = args[i].value;
                } else {
                    EXPECT_TRUE(memory.write_u64(f.stack() + 0x28 + (i - 4) * 8,
                                                 args[i].value).is_ok());
                }
            }
        } else {
            usize slot = 0;
            for (const Arg& a : args) {
                EXPECT_TRUE(memory.write_u32(f.stack() + 4 + slot * 4,
                                             static_cast<u32>(a.value)).is_ok());
                ++slot;
                if (a.wide) {
                    EXPECT_TRUE(memory.write_u32(
                        f.stack() + 4 + slot * 4,
                        static_cast<u32>(a.value >> 32)).is_ok());
                    ++slot;
                }
            }
        }
        Marshaler m(memory);
        m.attach_cpu(f.cpu);
        call_export(*found->second, m);
        if (m_is_64bit) return f.cpu.gpr.rax;
        if (wide_return) {
            return (f.cpu.gpr.rax & 0xFFFFFFFFull) |
                   ((f.cpu.gpr.rdx & 0xFFFFFFFFull) << 32);
        }
        return f.cpu.gpr.rax & 0xFFFFFFFFull;
    }

    u64 com(Frame& f, GuestAddr object, usize slot, std::vector<Arg> args,
            bool wide_return = false) {
        const u64 vtable = read_ptr(object);
        const u64 thunk = read_ptr(vtable + slot * (m_is_64bit ? 8u : 4u));
        const auto name = by_thunk.find(thunk);
        EXPECT_NE(name, by_thunk.end()) << "vtable slot " << slot;
        if (name == by_thunk.end()) return ~0ull;
        args.insert(args.begin(), Arg{object});
        return call(f, name->second, args, wide_return);
    }

    /// An HRESULT, whatever the upper half of RAX holds.
    u32 hr(Frame& f, GuestAddr object, usize slot, std::vector<Arg> args) {
        return static_cast<u32>(com(f, object, slot, std::move(args)));
    }

    GuestAddr device(Frame& f) {
        (void)memory.write_bytes(f.iid(), reinterpret_cast<const Byte*>(&IID_ID3D12DEVICE),
                                 sizeof(IID_ID3D12DEVICE));
        const u64 result = call(f, "D3D12CreateDevice",
                                {{0}, {D3D_FEATURE_LEVEL_11_0}, {f.iid()},
                                 {f.out()}});
        EXPECT_EQ(static_cast<u32>(result), kSOk);
        return read_ptr(f.out());
    }

    GuestAddr fence(Frame& f, GuestAddr dev, u64 initial) {
        (void)memory.write_bytes(f.iid(), reinterpret_cast<const Byte*>(&IID_ID3D12FENCE),
                                 sizeof(IID_ID3D12FENCE));
        const u32 result = hr(f, dev, DeviceSlot::CreateFence,
                              {wide(initial), {0}, {f.iid()}, {f.out()}});
        EXPECT_EQ(result, kSOk);
        return read_ptr(f.out());
    }

    u64 completed(Frame& f, GuestAddr fence) {
        return com(f, fence, FenceSlot::GetCompletedValue, {}, true);
    }

    /// A DIRECT queue: D3D12_COMMAND_QUEUE_DESC is four 32-bit fields
    /// (DIRECT, the priority, no flags, node 0) on x86 and x64.
    GuestAddr queue(Frame& f, GuestAddr dev,
                    u32 priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL) {
        const std::array<u32, 4> desc{0u, priority, 0u, 0u};
        EXPECT_TRUE(memory.write_bytes(f.values(), reinterpret_cast<const Byte*>(desc.data()),
                                       sizeof(desc))
                        .is_ok());
        (void)memory.write_bytes(f.iid(), reinterpret_cast<const Byte*>(&IID_ID3D12COMMANDQUEUE),
                                 sizeof(IID_ID3D12COMMANDQUEUE));
        const u32 result = hr(f, dev, DeviceSlot::CreateCommandQueue,
                              {{f.values()}, {f.iid()}, {f.out()}});
        EXPECT_EQ(result, kSOk);
        return read_ptr(f.out());
    }

    u32 signal(Frame& f, GuestAddr fence, u64 value) {
        return hr(f, fence, FenceSlot::Signal, {wide(value)});
    }

    /// SetEventOnMultipleFenceCompletion(ppFences, pFenceValues, NumFences,
    /// Flags, NULL), the arrays in @p f's scratch.
    u32 wait_multiple(Frame& f, GuestAddr dev,
                      const std::vector<std::pair<GuestAddr, u64>>& waits,
                      u32 flags) {
        for (usize i = 0; i < waits.size(); ++i) {
            write_ptr(f.fences() + i * (m_is_64bit ? 8u : 4u), waits[i].first);
            EXPECT_TRUE(memory.write_u64(f.values() + i * 8u, waits[i].second)
                            .is_ok());
        }
        return hr(f, dev, DeviceSlot::SetEventOnMultipleFenceCompletion,
                  {{f.fences()}, {f.values()},
                   {static_cast<u64>(waits.size())}, {flags}, {0}});
    }

    GuestMemory memory;
    std::unique_ptr<D3D12Manager> manager;
    DllExports exports;
    std::unordered_map<std::string, const ExportEntry*> by_name;
    std::unordered_map<u64, std::string> by_thunk;

private:
    bool m_is_64bit;
};

class D3D12FenceWaitTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        if (!::vitreo::graphics::MetalDevice::instance().available()) {
            GTEST_SKIP() << "no Metal device";
        }
        if (!d3d12_enabled()) {
            GTEST_SKIP() << "D3D12 explicitly disabled by VITREO_D3D12=0";
        }
        h = std::make_unique<Harness>(GetParam());
        caller = h->frame(0);
        dev = h->device(caller);
        ASSERT_NE(dev, 0u);
    }

    /// SetEventOnCompletion(@p value, NULL) on its own thread.
    std::future<u32> wait_async(GuestAddr fence, u64 value) {
        return std::async(std::launch::async, [this, fence, value] {
            Frame f = h->frame(1);
            return h->hr(f, fence, FenceSlot::SetEventOnCompletion,
                         {Harness::wide(value), {0}});
        });
    }

    /// The waiter's result, or -- when it is still blocked after the
    /// watchdog -- a test failure, with @p release run to let it go.
    template <typename Release>
    u32 finish(std::future<u32>& waiter, Release release) {
        if (waiter.wait_for(kWatchdog) != std::future_status::ready) {
            ADD_FAILURE() << "the blocking wait was never woken";
            release();
        }
        return waiter.get();
    }

    /// The fence's current backend timeline: a watchdog raises it to end a
    /// wait without the frontend lock a deadlocked thread may hold.
    std::shared_ptr<::vitreo::graphics::BackendFence> timeline_of(GuestAddr fence) {
        Frontend& frontend = h->manager->frontend();
        const FrontendLock lock(frontend);
        Fence* found = frontend.find<Fence>(fence, Kind::Fence);
        return found != nullptr ? found->timeline->backend : nullptr;
    }

    /// Signal(@p value) on another thread, then the blocked @p waiter's
    /// result, which must follow within kPrompt. A waiter still blocked
    /// after kHeldWatchdog (holding what the Signal needs) fails the test;
    /// raising @p timeline then lets both threads go.
    u32 signal_promptly(GuestAddr fence, u64 value, std::future<u32>& waiter,
                        const std::shared_ptr<::vitreo::graphics::BackendFence>& timeline) {
        const auto start = std::chrono::steady_clock::now();
        auto signaller = std::async(std::launch::async, [this, fence, value] {
            Frame f = h->frame(2);
            return h->signal(f, fence, value);
        });
        if (waiter.wait_for(kHeldWatchdog) != std::future_status::ready) {
            ADD_FAILURE() << "the blocked wait kept a lock the Signal needs";
            (void)timeline->signal_cpu(~0ull);
        }
        const auto elapsed = std::chrono::steady_clock::now() - start;
        const u32 result = waiter.get();
        EXPECT_EQ(signaller.get(), kSOk);
        EXPECT_LT(elapsed, kPrompt);
        return result;
    }

    std::unique_ptr<Harness> h;
    Frame caller;
    GuestAddr dev{0};
};

INSTANTIATE_TEST_SUITE_P(Bitness, D3D12FenceWaitTest,
                         ::testing::Values(true, false),
                         [](const auto& info) {
                             return info.param ? "x64" : "x86";
                         });

TEST_P(D3D12FenceWaitTest, NullEventWaitReturnsWhenAnotherThreadSignals) {
    const GuestAddr fence = h->fence(caller, dev, 0);
    ASSERT_NE(fence, 0u);
    auto waiter = wait_async(fence, 5);
    // Nothing has signalled 5 yet, so a correct wait is still blocked.
    EXPECT_EQ(waiter.wait_for(50ms), std::future_status::timeout);
    Frame signaller = h->frame(2);
    EXPECT_EQ(h->signal(signaller, fence, 5), kSOk);
    EXPECT_EQ(finish(waiter, [&] { (void)h->signal(caller, fence, ~0ull); }),
              kSOk);
    EXPECT_EQ(h->completed(caller, fence), 5u);
}

TEST_P(D3D12FenceWaitTest, NullEventWaitFollowsALoweredFenceToItsNewValue) {
    // Measured (d12core_facts_probe fence_after_lower): Signal sets the
    // fence even below its value. The waiter must end when the FENCE
    // reaches 30, on the timeline the lowering put in place.
    const GuestAddr fence = h->fence(caller, dev, 20);
    ASSERT_NE(fence, 0u);
    auto waiter = wait_async(fence, 30);
    EXPECT_EQ(waiter.wait_for(50ms), std::future_status::timeout);
    Frame signaller = h->frame(2);
    EXPECT_EQ(h->signal(signaller, fence, 10), kSOk);
    EXPECT_EQ(h->completed(caller, fence), 10u);
    EXPECT_EQ(waiter.wait_for(50ms), std::future_status::timeout)
        << "lowering the fence does not reach 30";
    EXPECT_EQ(h->signal(signaller, fence, 30), kSOk);
    EXPECT_EQ(finish(waiter, [&] { (void)h->signal(caller, fence, ~0ull); }),
              kSOk);
    EXPECT_EQ(h->completed(caller, fence), 30u);
}

TEST_P(D3D12FenceWaitTest, DeviceRemovalReleasesANullEventWait) {
    // Learn (ID3D12Fence::GetCompletedValue): a removed device's fence
    // reads UINT64_MAX, which satisfies every value, and the blocked call
    // returns S_OK (measured, d3d12_fence_wait_probe "removed").
    const GuestAddr fence = h->fence(caller, dev, 0);
    ASSERT_NE(fence, 0u);
    auto waiter = wait_async(fence, 100);
    EXPECT_EQ(waiter.wait_for(50ms), std::future_status::timeout);
    Frame remover = h->frame(2);
    (void)h->com(remover, dev, DeviceSlot::RemoveDevice, {});
    EXPECT_EQ(finish(waiter, [&] { (void)h->signal(caller, fence, ~0ull); }),
              kSOk);
    EXPECT_EQ(h->completed(caller, fence), ~0ull);
}

TEST_P(D3D12FenceWaitTest, MultipleFenceWaitAllNeedsEveryFence) {
    const GuestAddr a = h->fence(caller, dev, 0);
    const GuestAddr b = h->fence(caller, dev, 0);
    ASSERT_NE(a, 0u);
    ASSERT_NE(b, 0u);
    auto waiter = std::async(std::launch::async, [&] {
        Frame f = h->frame(1);
        return h->wait_multiple(f, dev, {{a, 1}, {b, 2}}, 0);
    });
    Frame signaller = h->frame(2);
    EXPECT_EQ(h->signal(signaller, a, 1), kSOk);
    EXPECT_EQ(waiter.wait_for(50ms), std::future_status::timeout)
        << "wait-all returned with one fence still short";
    EXPECT_EQ(h->signal(signaller, b, 2), kSOk);
    EXPECT_EQ(finish(waiter,
                     [&] {
                         (void)h->signal(caller, a, ~0ull);
                         (void)h->signal(caller, b, ~0ull);
                     }),
              kSOk);
}

TEST_P(D3D12FenceWaitTest, MultipleFenceWaitAnyNeedsOneFence) {
    const GuestAddr a = h->fence(caller, dev, 0);
    const GuestAddr b = h->fence(caller, dev, 0);
    ASSERT_NE(a, 0u);
    ASSERT_NE(b, 0u);
    auto waiter = std::async(std::launch::async, [&] {
        Frame f = h->frame(1);
        return h->wait_multiple(f, dev, {{a, 1}, {b, 2}},
                                D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY);
    });
    EXPECT_EQ(waiter.wait_for(50ms), std::future_status::timeout);
    Frame signaller = h->frame(2);
    EXPECT_EQ(h->signal(signaller, b, 2), kSOk);
    EXPECT_EQ(finish(waiter, [&] { (void)h->signal(caller, a, ~0ull); }), kSOk);
    EXPECT_EQ(h->completed(caller, a), 0u) << "the other fence is untouched";
}

// A thread that already holds the frontend lock -- a guest callback made
// under it re-entering D3D12 -- gives the whole hold up while it waits: on
// Windows nothing a fence wait holds is needed by the Signal that ends it
// (measured, d3d12_fence_wait_probe "callback").
TEST_P(D3D12FenceWaitTest, NullEventWaitUnderAHeldFrontendLockLetsAnotherThreadSignal) {
    const GuestAddr fence = h->fence(caller, dev, 0);
    ASSERT_NE(fence, 0u);
    const auto timeline = timeline_of(fence);
    ASSERT_NE(timeline, nullptr);
    std::promise<void> holding;
    std::atomic<u32> depth_after{0};
    auto waiter = std::async(std::launch::async, [&] {
        Frame f = h->frame(1);
        const FrontendLock outer(h->manager->frontend());
        holding.set_value();
        const u32 result = h->hr(f, fence, FenceSlot::SetEventOnCompletion,
                                 {Harness::wide(5), {0}});
        depth_after.store(h->manager->frontend().lock_depth());
        return result;
    });
    holding.get_future().wait();
    EXPECT_EQ(waiter.wait_for(50ms), std::future_status::timeout);
    EXPECT_EQ(signal_promptly(fence, 5, waiter, timeline), kSOk);
    EXPECT_EQ(depth_after.load(), 1u) << "the outer hold is taken back";
    EXPECT_EQ(h->completed(caller, fence), 5u);
}

// The held scenario through the frontend's own guest callback: the
// ID3DDestructionNotifier callback the destroying Release runs blocks on a
// fence another thread signals: on Windows the wait ends at the Signal, and
// Release returns after its callback (measured, d3d12_fence_wait_probe
// "callback"). Guest code runs outside the frontend lock.
TEST_P(D3D12FenceWaitTest, NullEventWaitInADestructionCallbackLetsAnotherThreadSignal) {
    const GuestAddr fence = h->fence(caller, dev, 0);
    const GuestAddr doomed = h->fence(caller, dev, 0);
    ASSERT_NE(fence, 0u);
    ASSERT_NE(doomed, 0u);
    const auto timeline = timeline_of(fence);
    ASSERT_NE(timeline, nullptr);
    ASSERT_TRUE(h->memory.write_bytes(caller.iid(),
                                      reinterpret_cast<const Byte*>(&IID_ID3DDESTRUCTIONNOTIFIER),
                                      sizeof(IID_ID3DDESTRUCTIONNOTIFIER))
                    .is_ok());
    ASSERT_EQ(h->hr(caller, doomed, FenceSlot::QueryInterface,
                    {{caller.iid()}, {caller.out()}}),
              kSOk);
    const GuestAddr notifier = h->read_ptr(caller.out());
    ASSERT_EQ(h->hr(caller, notifier,
                    DestructionNotifierSlot::RegisterDestructionCallback,
                    {{kDestructionCallback}, {kCallbackData}, {caller.out()}}),
              kSOk);
    EXPECT_EQ(h->hr(caller, notifier, DestructionNotifierSlot::Release, {}), 1u);

    std::promise<void> entered;
    std::atomic<u32> depth_in_callback{~0u};
    std::atomic<u32> callback_result{~0u};
    h->manager->set_guest_function_caller(
        [&](GuestAddr function, const u64* args, usize count) -> u64 {
            EXPECT_EQ(function, kDestructionCallback);
            EXPECT_EQ(count, 1u);
            EXPECT_EQ(count == 1 ? args[0] : 0, kCallbackData);
            depth_in_callback.store(h->manager->frontend().lock_depth());
            entered.set_value();
            Frame nested = h->frame(3);
            callback_result.store(
                h->hr(nested, fence, FenceSlot::SetEventOnCompletion,
                      {Harness::wide(5), {0}}));
            return 0;
        });
    auto releaser = std::async(std::launch::async, [&] {
        Frame f = h->frame(1);
        return h->hr(f, doomed, FenceSlot::Release, {});
    });
    auto callback = entered.get_future();
    ASSERT_EQ(callback.wait_for(kHeldWatchdog), std::future_status::ready)
        << "the destruction callback never ran";
    EXPECT_EQ(depth_in_callback.load(), 0u)
        << "guest code ran under the frontend lock";
    EXPECT_EQ(releaser.wait_for(50ms), std::future_status::timeout)
        << "Release returns after its callback";
    EXPECT_EQ(signal_promptly(fence, 5, releaser, timeline), 0u);
    EXPECT_EQ(callback_result.load(), kSOk);
    h->manager->set_guest_function_caller(nullptr);
}

// Learn: the call returns once the fence has reached the value, so one
// already reached (equal or below) never blocks, with or without a hold
// (measured, d3d12_fence_wait_probe "reached").
TEST_P(D3D12FenceWaitTest, NullEventWaitForAReachedValueReturnsAtOnce) {
    const GuestAddr fence = h->fence(caller, dev, 7);
    ASSERT_NE(fence, 0u);
    for (const bool held : {false, true}) {
        for (const u64 value : {u64{0}, u64{5}, u64{7}}) {
            const auto start = std::chrono::steady_clock::now();
            auto waiter = std::async(std::launch::async, [&] {
                Frame f = h->frame(1);
                std::optional<FrontendLock> outer;
                if (held) outer.emplace(h->manager->frontend());
                return h->hr(f, fence, FenceSlot::SetEventOnCompletion,
                             {Harness::wide(value), {0}});
            });
            EXPECT_EQ(finish(waiter, [&] { (void)h->signal(caller, fence, ~0ull); }),
                      kSOk)
                << "value " << value << (held ? " under a hold" : "");
            EXPECT_LT(std::chrono::steady_clock::now() - start, kPrompt);
        }
    }
    EXPECT_EQ(h->completed(caller, fence), 7u);
}

// Every thread blocked on the fence is woken once its own value is reached,
// and only then (measured, d3d12_fence_wait_probe "waiters").
TEST_P(D3D12FenceWaitTest, EveryBlockedWaiterIsWokenAtItsValue) {
    const GuestAddr fence = h->fence(caller, dev, 0);
    ASSERT_NE(fence, 0u);
    const auto wait_on = [&](usize slot, u64 value) {
        return std::async(std::launch::async, [this, fence, slot, value] {
            Frame f = h->frame(slot);
            return h->hr(f, fence, FenceSlot::SetEventOnCompletion,
                         {Harness::wide(value), {0}});
        });
    };
    auto low = wait_on(1, 3);
    auto high = wait_on(3, 5);
    auto high_too = wait_on(4, 5);
    EXPECT_EQ(low.wait_for(50ms), std::future_status::timeout);
    Frame signaller = h->frame(2);
    EXPECT_EQ(h->signal(signaller, fence, 3), kSOk);
    const auto release = [&] { (void)h->signal(caller, fence, ~0ull); };
    EXPECT_EQ(finish(low, release), kSOk);
    EXPECT_EQ(high.wait_for(50ms), std::future_status::timeout);
    EXPECT_EQ(high_too.wait_for(0ms), std::future_status::timeout);
    EXPECT_EQ(h->signal(signaller, fence, 5), kSOk);
    EXPECT_EQ(finish(high, release), kSOk);
    EXPECT_EQ(finish(high_too, release), kSOk);
}

// ID3D12CommandQueue::Signal sets the fence when the GPU reaches it: the
// backend's completion notification alone wakes the blocked wait (measured,
// d3d12_fence_wait_probe "queue").
TEST_P(D3D12FenceWaitTest, QueueSignalCompletionWakesANullEventWait) {
    const GuestAddr fence = h->fence(caller, dev, 0);
    const GuestAddr queue = h->queue(caller, dev);
    ASSERT_NE(fence, 0u);
    ASSERT_NE(queue, 0u);
    auto waiter = wait_async(fence, 9);
    EXPECT_EQ(waiter.wait_for(50ms), std::future_status::timeout);
    Frame submitter = h->frame(2);
    EXPECT_EQ(h->hr(submitter, queue, CommandQueueSlot::Signal,
                    {{fence}, Harness::wide(9)}),
              kSOk);
    EXPECT_EQ(finish(waiter, [&] { (void)h->signal(caller, fence, ~0ull); }),
              kSOk);
    EXPECT_EQ(h->completed(caller, fence), 9u);
}

// An RHI thread arms its frame event (SetEventOnCompletion with an event)
// and reads descriptions while the submission thread replays under a shared
// frontend hold. Those calls must not wait for the replay: an exclusive one
// would, and its writer flag would hold back every recording thread too.
TEST_P(D3D12FenceWaitTest, EventArmAndDescriptionsDoNotWaitForASharedReplayHold) {
    const GuestAddr fence = h->fence(caller, dev, 0);
    const GuestAddr queue = h->queue(caller, dev);
    ASSERT_NE(fence, 0u);
    ASSERT_NE(queue, 0u);
    auto& signaler = GpuEventSignaler::instance();
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<u64> signalled;
    signaler.set_signal_function([&](u64 handle) {
        std::lock_guard<std::mutex> lock(mutex);
        signalled.push_back(handle);
        changed.notify_all();
    });
    constexpr u64 kEvent = 0x7101;
    constexpr u64 kReachedEvent = 0x7102;

    std::promise<void> holding;
    std::promise<void> release;
    auto replay = std::async(std::launch::async, [&] {
        const FrontendLock shared(h->manager->frontend(), FrontendRwLock::Mode::Shared);
        holding.set_value();
        release.get_future().wait();
    });
    holding.get_future().wait();
    auto rhi = std::async(std::launch::async, [&] {
        Frame f = h->frame(1);
        const u32 armed = h->hr(f, fence, FenceSlot::SetEventOnCompletion,
                                {Harness::wide(5), {kEvent}});
        // Learn: a value the fence has already reached sets the event at once.
        const u32 reached = h->hr(f, fence, FenceSlot::SetEventOnCompletion,
                                  {Harness::wide(0), {kReachedEvent}});
        const u64 desc = h->com(f, queue, CommandQueueSlot::GetDesc, {{f.out()}});
        return std::make_tuple(armed, reached, desc == f.out());
    });
    const bool prompt = rhi.wait_for(kPrompt) == std::future_status::ready;
    EXPECT_TRUE(prompt) << "the calls waited for the shared replay hold";
    const auto was_set = [&](u64 handle, auto timeout) {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_for(lock, timeout, [&] {
            return std::find(signalled.begin(), signalled.end(), handle) != signalled.end();
        });
    };
    if (prompt) {
        EXPECT_TRUE(was_set(kReachedEvent, kPrompt))
            << "an event for a reached value was not set at once";
        EXPECT_FALSE(was_set(kEvent, 0ms)) << "the event was set before its value";
    }
    release.set_value();
    replay.get();
    const auto [armed, reached, desc_returned] = rhi.get();
    EXPECT_EQ(armed, kSOk);
    EXPECT_EQ(reached, kSOk);
    EXPECT_TRUE(desc_returned) << "GetDesc returns its out pointer";

    EXPECT_EQ(h->signal(caller, fence, 5), kSOk);
    EXPECT_TRUE(was_set(kEvent, kWatchdog))
        << "the event armed under the shared hold was never set";
    signaler.set_signal_function(nullptr);
}

// The race the old 20 ms slices papered over: the signalling thread lowers
// the fence (a new backend timeline) and raises it to the waited value while
// the waiter is entering its park. Every iteration must end, with no timeout
// anywhere; the watchdog fails the test if one does not.
TEST(D3D12FenceWaitStress, SignalAndReplaceRacesNeverLoseAWake) {
    if (!::vitreo::graphics::MetalDevice::instance().available()) {
        GTEST_SKIP() << "no Metal device";
    }
    if (!d3d12_enabled()) {
        GTEST_SKIP() << "D3D12 explicitly disabled by VITREO_D3D12=0";
    }
    constexpr u64 kIterations = 10000;
    Harness h(true);
    Frame caller = h.frame(0);
    const GuestAddr dev = h.device(caller);
    ASSERT_NE(dev, 0u);
    const GuestAddr fence = h.fence(caller, dev, 0);
    ASSERT_NE(fence, 0u);

    std::atomic<u64> started{0};
    std::atomic<bool> stop{false};
    std::atomic<u64> failures{0};
    auto waiter = std::async(std::launch::async, [&] {
        Frame f = h.frame(1);
        for (u64 i = 1; i <= kIterations && !stop.load(); ++i) {
            started.store(i, std::memory_order_release);
            const u32 result = h.hr(f, fence, FenceSlot::SetEventOnCompletion,
                                    {Harness::wide(i * 2), {0}});
            if (result != kSOk) failures.fetch_add(1);
        }
    });
    auto signaller = std::async(std::launch::async, [&] {
        Frame f = h.frame(2);
        for (u64 i = 1; i <= kIterations && !stop.load(); ++i) {
            while (started.load(std::memory_order_acquire) < i && !stop.load()) {
                std::this_thread::yield();
            }
            // Below every value waited for so far, then exactly the target.
            (void)h.signal(f, fence, i % 2 == 0 ? 0 : i);
            (void)h.signal(f, fence, i * 2);
        }
    });
    const auto deadline = std::chrono::steady_clock::now() + kWatchdog;
    const bool finished =
        waiter.wait_until(deadline) == std::future_status::ready &&
        signaller.wait_until(deadline) == std::future_status::ready;
    if (!finished) {
        stop.store(true);
        signaller.wait();
        (void)h.signal(caller, fence, ~0ull);
        waiter.wait();
    }
    EXPECT_TRUE(finished) << "a blocking wait was never woken (iteration "
                          << started.load() << ")";
    EXPECT_EQ(failures.load(), 0u);
}

// The backend notification under the waits above, on a Metal timeline.
TEST(GpuFenceWait, WaitForFenceValueReturnsWhenAnotherThreadSignals) {
    auto& device = ::vitreo::graphics::MetalDevice::instance();
    if (!device.available() || !device.supports_fences()) {
        GTEST_SKIP() << "no Metal timeline fences";
    }
    std::shared_ptr<::vitreo::graphics::BackendFence> fence = device.create_fence(0);
    ASSERT_NE(fence, nullptr);
    auto waiter = std::async(std::launch::async,
                             [&] { return wait_for_fence_value(*fence, 3); });
    EXPECT_EQ(waiter.wait_for(50ms), std::future_status::timeout);
    ASSERT_TRUE(fence->signal_cpu(3));
    if (waiter.wait_for(kWatchdog) != std::future_status::ready) {
        ADD_FAILURE() << "the notification never woke the waiter";
        (void)fence->signal_cpu(~0ull);
    }
    EXPECT_TRUE(waiter.get());
}

// SetEventOnCompletion with an event: the bridge sets it from the fence's
// notification, and a lowering Signal's new timeline is armed again.
TEST(GpuFenceWait, EventBridgeIsWokenByTheFenceIncludingAfterARebind) {
    auto& device = ::vitreo::graphics::MetalDevice::instance();
    if (!device.available() || !device.supports_fences()) {
        GTEST_SKIP() << "no Metal timeline fences";
    }
    auto& signaler = GpuEventSignaler::instance();
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<u64> signalled;
    signaler.set_signal_function([&](u64 handle) {
        std::lock_guard<std::mutex> lock(mutex);
        signalled.push_back(handle);
        changed.notify_all();
    });
    const auto wait_for_handle = [&](u64 handle) {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_for(lock, kWatchdog, [&] {
            return std::find(signalled.begin(), signalled.end(), handle) !=
                   signalled.end();
        });
    };
    auto first = device.create_fence(0);
    auto replacement = device.create_fence(0);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(replacement, nullptr);

    signaler.signal_when(first.get(), 2, 0x7001);
    ASSERT_TRUE(first->signal_cpu(2));
    EXPECT_TRUE(wait_for_handle(0x7001)) << "the fence never woke the bridge";

    signaler.signal_when(first.get(), 5, 0x7002);
    signaler.rebind(first.get(), replacement.get());
    ASSERT_TRUE(replacement->signal_cpu(5));
    EXPECT_TRUE(wait_for_handle(0x7002))
        << "the replacement timeline was never armed";
    signaler.cancel(first.get());
    signaler.cancel(replacement.get());
    signaler.set_signal_function(nullptr);
}

// Learn (ID3D12Fence::SetEventOnCompletion): the event is set when the
// fence reaches the value. A submission completion still running (a
// Present's frame, DXGI's latency semaphore) must not hold it: Windows wakes
// the waiter within ~0.3 ms of the GPU reaching the value (oracle
// dxgi_latency_waitable_probe), while one signaler thread blocked in the
// frame's completion set it only after the whole frame. Completions keep
// their own order: the second action runs after the first.
TEST(GpuFenceWait, FenceEventIsSetWhileASubmissionCompletionIsPending) {
    auto& device = ::vitreo::graphics::MetalDevice::instance();
    if (!device.available() || !device.supports_fences()) {
        GTEST_SKIP() << "no Metal timeline fences";
    }
    struct Gate : ::vitreo::graphics::GpuCompletion {
        std::shared_future<void> open;
        bool wait() override {
            open.wait();
            return true;
        }
        bool ready() const override {
            return open.wait_for(0s) == std::future_status::ready;
        }
    };
    auto& signaler = GpuEventSignaler::instance();
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<u64> signalled;
    signaler.set_signal_function([&](u64 handle) {
        std::lock_guard<std::mutex> lock(mutex);
        signalled.push_back(handle);
        changed.notify_all();
    });
    const auto wait_for_handle = [&](u64 handle, auto timeout) {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_for(lock, timeout, [&] {
            return std::find(signalled.begin(), signalled.end(), handle) !=
                   signalled.end();
        });
    };
    std::promise<void> release;
    auto frame = std::make_shared<Gate>();
    frame->open = release.get_future().share();
    std::vector<int> order;
    signaler.run_after(frame, [&] {
        std::lock_guard<std::mutex> lock(mutex);
        order.push_back(1);
    });
    auto next = std::make_shared<Gate>();
    next->open = frame->open;
    signaler.run_after(next, [&] {
        std::lock_guard<std::mutex> lock(mutex);
        order.push_back(2);
        changed.notify_all();
    });
    auto fence = device.create_fence(0);
    ASSERT_NE(fence, nullptr);
    signaler.signal_when(fence.get(), 4, 0x7101);
    ASSERT_TRUE(fence->signal_cpu(4));
    EXPECT_TRUE(wait_for_handle(0x7101, 2s))
        << "the fence event waited behind an unfinished submission completion";
    {
        std::lock_guard<std::mutex> lock(mutex);
        EXPECT_TRUE(order.empty()) << "a completion ran before its submission finished";
    }
    release.set_value();
    {
        std::unique_lock<std::mutex> lock(mutex);
        EXPECT_TRUE(changed.wait_for(lock, kWatchdog, [&] { return order.size() == 2; }));
        EXPECT_EQ(order, (std::vector<int>{1, 2}));
    }
    signaler.cancel(fence.get());
    signaler.set_signal_function(nullptr);
}

// Learn, D3D12_COMMAND_QUEUE_PRIORITY_HIGH: such a queue runs beside the
// others; only fences order them. A program that composes its frames there
// waits for that work on the CPU while another queue still renders.
TEST_P(D3D12FenceWaitTest, HighPriorityQueueDoesNotWaitForNormalOnes) {
    const GuestAddr normal = h->queue(caller, dev);
    const GuestAddr high = h->queue(caller, dev, D3D12_COMMAND_QUEUE_PRIORITY_HIGH);
    ASSERT_NE(normal, 0u);
    ASSERT_NE(high, 0u);
    const GuestAddr gate = h->fence(caller, dev, 0);
    const GuestAddr rendered = h->fence(caller, dev, 0);
    const GuestAddr composed = h->fence(caller, dev, 0);
    const auto held = timeline_of(gate);
    const auto rendered_at = timeline_of(rendered);
    const auto composed_at = timeline_of(composed);
    ASSERT_TRUE(held && rendered_at && composed_at);
    {
        // As if a queue had submitted the signal: the wait goes to the GPU,
        // where it stands for the long work of a frame.
        Frontend& frontend = h->manager->frontend();
        const FrontendLock lock(frontend);
        frontend.find<Fence>(gate, Kind::Fence)->timeline->submitted.store(1);
    }
    using Queue = CommandQueueSlot;
    const auto op = [&](GuestAddr queue, usize slot, GuestAddr fence, u64 value) {
        EXPECT_EQ(h->hr(caller, queue, slot, {{fence}, Harness::wide(value)}), kSOk);
    };
    op(normal, Queue::Wait, gate, 1);
    op(normal, Queue::Signal, rendered, 1);
    op(high, Queue::Signal, composed, 1);
    EXPECT_TRUE(composed_at->wait_cpu(1, 10'000'000'000ull))
        << "the HIGH queue waited for the normal one";
    EXPECT_EQ(rendered_at->completed_value(), 0u);
    // A wait on the other queue's fence is still one.
    op(high, Queue::Wait, rendered, 1);
    op(high, Queue::Signal, composed, 2);
    EXPECT_FALSE(composed_at->wait_cpu(2, 50'000'000ull));
    // And the other way round.
    op(normal, Queue::Wait, composed, 2);
    op(normal, Queue::Signal, rendered, 2);
    ASSERT_TRUE(held->signal_cpu(1));
    EXPECT_TRUE(rendered_at->wait_cpu(2, 10'000'000'000ull));
    EXPECT_EQ(composed_at->completed_value(), 2u);
}

// What frees a frame of a HIGH queue's swap chain does not queue behind the
// normal queues' completions.
TEST(GpuFenceWait, IndependentActionsDoNotWaitForOthers) {
    struct Gate final : ::vitreo::graphics::GpuCompletion {
        std::shared_future<void> open;
        bool wait() override {
            open.wait();
            return true;
        }
    };
    auto& signaler = GpuEventSignaler::instance();
    std::promise<void> release_first, release_second, first, second;
    auto blocked = std::make_shared<Gate>();
    blocked->open = release_first.get_future().share();
    auto ready = std::make_shared<Gate>();
    ready->open = release_second.get_future().share();
    release_second.set_value();
    signaler.run_after(blocked, [&] { first.set_value(); });
    signaler.run_after(ready, [&] { second.set_value(); }, GpuEventSignaler::Order::Independent);
    EXPECT_EQ(second.get_future().wait_for(kWatchdog), std::future_status::ready);
    release_first.set_value();
    first.get_future().wait();
}

// TerminateThread's exit callback wakes the terminated thread's blocking
// fence waits (it then sees its terminate flag and returns).
TEST(GpuFenceWait, CancelForAThreadWakesItsParkedWait) {
    auto word = std::make_shared<FenceWakeWord>();
    std::promise<std::pair<u32, u32>> parked;  // thread id, word seen
    auto waiter = std::async(std::launch::async, [&] {
        const FenceWaitScope scope(*word);
        const u32 seen = word->load();
        parked.set_value({ThreadManager::get_current_thread_id_static(), seen});
        word->wait(seen);
        return word->load();
    });
    const auto [thread_id, seen] = parked.get_future().get();
    cancel_fence_waits_for_thread(thread_id);
    if (waiter.wait_for(kWatchdog) != std::future_status::ready) {
        ADD_FAILURE() << "the cancel never woke the wait";
        word->wake();
    }
    EXPECT_NE(waiter.get(), seen);
}

}  // namespace
}  // namespace vitreo::winapi
