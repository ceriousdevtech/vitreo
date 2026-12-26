/// @file test_loader_lock.cpp
/// @brief Tests for the process loader lock: recursive serialization of
///        DllMain (https://learn.microsoft.com/en-us/windows/win32/dlls/dllmain),
///        acquire() giving up when SuspendThread / TerminateThread target
///        a thread waiting for it, LdrLockLoaderLock /
///        LdrUnlockLoaderLock holding that same lock, and operations on
///        loaded modules not waiting for it.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <winapi/system/ntdll/thread/thread.hpp>
#include <winapi/system/ntdll/thread/thread_suspend.hpp>
#include "winapi/system/ntdll/loader/loader_lock.hpp"
#include <winapi/system/ntdll/loader/module.hpp>
#include <winapi/system/ntdll/ntdll_ext.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/core/thunk_registry.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <capsule/vfs/vfs.hpp>
#include "module_test_fixture.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using vitreo::winapi::ntdll::LoaderLock;

namespace {
std::atomic<u32> g_next_test_tid{0x52000000u};
u32 fresh_tid() { return g_next_test_tid.fetch_add(1); }

/// Watchdog, not a timing assertion: a missed wake fails the test after
/// @p budget instead of hanging it.
template <typename Done>
bool wait_until(Done done, std::chrono::seconds budget = std::chrono::seconds(10)) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (!done()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::yield();
    }
    return true;
}

bool try_lock_from_other_thread(LoaderLock& loader) {
    bool got = false;
    std::thread other([&] {
        got = loader.try_lock();
        if (got) loader.unlock();
    });
    other.join();
    return got;
}
}  // namespace

// The owning thread re-enters (a DllMain that loads a dependency); another
// thread gets the lock only after every acquisition is released.
TEST(LoaderLock, RecursiveAcquisitionBySameThread) {
    LoaderLock loader;
    loader.lock();
    EXPECT_TRUE(loader.try_lock());
    EXPECT_TRUE(loader.acquire([] { return false; }));
    {
        std::lock_guard<LoaderLock> nested(loader);
        EXPECT_FALSE(try_lock_from_other_thread(loader));
    }
    loader.unlock();
    loader.unlock();
    EXPECT_FALSE(try_lock_from_other_thread(loader));
    loader.unlock();
    EXPECT_TRUE(try_lock_from_other_thread(loader));
}

// Two threads contending never run their critical sections at once.
TEST(LoaderLock, ContentionSerializes) {
    LoaderLock loader;
    std::atomic<int> inside{0};
    std::atomic<bool> overlapped{false};
    int counter = 0;
    constexpr int kIterations = 20000;
    auto body = [&] {
        for (int i = 0; i < kIterations; ++i) {
            std::lock_guard<LoaderLock> held(loader);
            if (inside.fetch_add(1) != 0) overlapped = true;
            ++counter;
            inside.fetch_sub(1);
        }
    };
    std::thread a(body);
    std::thread b(body);
    a.join();
    b.join();
    EXPECT_FALSE(overlapped.load());
    EXPECT_EQ(counter, 2 * kIterations);
}

// A thread blocked in lock() proceeds when the holder releases.
TEST(LoaderLock, BlockedLockProceedsOnRelease) {
    LoaderLock loader;
    loader.lock();
    std::atomic<bool> acquired{false};
    std::thread waiter([&] {
        std::lock_guard<LoaderLock> held(loader);
        acquired = true;
    });
    EXPECT_FALSE(acquired.load());
    loader.unlock();
    EXPECT_TRUE(wait_until([&] { return acquired.load(); }));
    waiter.join();
}

// A pending request wins over a free lock: acquire() does not take it.
TEST(LoaderLock, CancelledAcquireDoesNotTakeAFreeLock) {
    LoaderLock loader;
    EXPECT_FALSE(loader.acquire([] { return true; }));
    EXPECT_TRUE(try_lock_from_other_thread(loader));
}

// wake_waiters() (process exit) makes a blocked acquire() re-check and leave.
TEST(LoaderLock, WakeWaitersReleasesBlockedAcquire) {
    LoaderLock loader;
    loader.lock();
    std::atomic<bool> exited{false};
    std::atomic<int> checks{0};
    std::atomic<int> result{-1};
    std::thread waiter([&] {
        result = loader.acquire([&] {
            ++checks;
            return exited.load();
        }) ? 1 : 0;
    });
    // The first check runs under the internal mutex, which the waiter holds
    // until it is parked, so a wake issued after it cannot be missed.
    EXPECT_TRUE(wait_until([&] { return checks.load() > 0; }));
    exited = true;
    loader.wake_waiters();
    const bool left = wait_until([&] { return result.load() != -1; });
    loader.unlock();
    waiter.join();
    EXPECT_TRUE(left);
    EXPECT_EQ(result.load(), 0);
}

namespace {
/// A published guest thread running the thread-attach/detach wait: park at
/// a checkpoint on suspend, leave on terminate, otherwise wait for the lock.
struct LoaderWaiter {
    LoaderLock& loader;
    const u32 tid = fresh_tid();
    std::atomic<int> checks{0};
    std::atomic<bool> acquired{false};
    std::atomic<bool> left{false};
    std::thread thread;

    explicit LoaderWaiter(LoaderLock& l) : loader(l) {
        thread = std::thread([this] {
            ThreadManager::set_current_thread_id(tid);
            cpu::CpuState live{};
            live.init_long_mode();
            auto guard = ThreadSuspendRegistry::instance().publish(tid, &live);
            for (;;) {
                guard.checkpoint();
                if (guard.terminate_requested()) break;
                if (loader.acquire([&] {
                        ++checks;
                        return guard.suspend_pending();
                    })) {
                    acquired = true;
                    loader.unlock();
                    break;
                }
            }
            left = true;
        });
    }
};
}  // namespace

// Suspend wakes the waiter so it parks (SuspendThread returns), and the
// following terminate ends it without the loader lock: a terminated thread
// never runs DLL_THREAD_ATTACH.
TEST(LoaderLock, SuspendThenTerminateReleasesBlockedAcquire) {
    LoaderLock loader;
    loader.lock();
    LoaderWaiter waiter(loader);
    EXPECT_TRUE(wait_until([&] { return waiter.checks.load() > 0; }));

    std::atomic<bool> suspended{false};
    std::atomic<bool> terminated{false};
    std::thread control([&] {
        ThreadSuspendRegistry::instance().request_suspend(waiter.tid);
        suspended = true;
        ThreadSuspendRegistry::instance().request_terminate(waiter.tid);
        terminated = true;
    });
    const bool in_time = wait_until(
        [&] { return terminated.load() && waiter.left.load(); });
    // Releasing also unblocks a waiter whose wake was lost, so a failure
    // still unwinds.
    loader.unlock();
    control.join();
    waiter.thread.join();
    EXPECT_TRUE(in_time);
    EXPECT_TRUE(suspended.load());
    EXPECT_FALSE(waiter.acquired.load());
}

TEST(LoaderLock, TerminateReleasesBlockedAcquire) {
    LoaderLock loader;
    loader.lock();
    LoaderWaiter waiter(loader);
    EXPECT_TRUE(wait_until([&] { return waiter.checks.load() > 0; }));

    std::atomic<bool> terminated{false};
    std::thread control([&] {
        ThreadSuspendRegistry::instance().request_terminate(waiter.tid);
        terminated = true;
    });
    const bool in_time = wait_until(
        [&] { return terminated.load() && waiter.left.load(); });
    loader.unlock();
    control.join();
    waiter.thread.join();
    EXPECT_TRUE(in_time);
    EXPECT_FALSE(waiter.acquired.load());
}

// After a suspend/resume pair the waiter goes back to waiting and takes the
// lock once it is released.
TEST(LoaderLock, ResumedWaiterAcquiresOnRelease) {
    LoaderLock loader;
    loader.lock();
    LoaderWaiter waiter(loader);
    EXPECT_TRUE(wait_until([&] { return waiter.checks.load() > 0; }));

    std::atomic<bool> suspended{false};
    std::thread control([&] {
        ThreadSuspendRegistry::instance().request_suspend(waiter.tid);
        suspended = true;
    });
    const bool parked_in_time = wait_until([&] { return suspended.load(); });
    if (!parked_in_time) loader.unlock();
    control.join();
    ThreadSuspendRegistry::instance().request_resume(waiter.tid);
    if (parked_in_time) loader.unlock();
    EXPECT_TRUE(wait_until([&] { return waiter.left.load(); }));
    waiter.thread.join();
    EXPECT_TRUE(parked_in_time);
    EXPECT_TRUE(waiter.acquired.load());
}

// =============================================================================
// LdrLockLoaderLock / LdrUnlockLoaderLock
// =============================================================================

namespace {
constexpr u32 kLdrLockTryOnly = 0x2u;
constexpr u32 kDispositionAcquired = 1u;
constexpr u32 kDispositionNotAcquired = 2u;

/// One guest thread calling ntdll exports: its own registers and stack over
/// the shared guest memory.
class LdrCaller {
public:
    /// Gives the calling host thread a guest thread id of its own until the
    /// caller is destroyed.
    LdrCaller(GuestMemory& memory, bool x64, GuestAddr sp)
        : m_memory(memory), m_x64(x64), m_sp(sp), m_marshaler(memory) {
        ThreadManager::set_current_thread_id(m_tid);
        if (x64) m_cpu.init_long_mode(); else m_cpu.init_protected_mode();
        m_marshaler.attach_cpu(m_cpu);
    }
    ~LdrCaller() { ThreadManager::set_current_thread_id(m_previous_tid); }
    LdrCaller(const LdrCaller&) = delete;
    LdrCaller& operator=(const LdrCaller&) = delete;

    u32 tid() const { return m_tid; }
    cpu::CpuState& cpu() { return m_cpu; }

    u32 call(const ExportEntry& entry, std::initializer_list<u64> args) {
        m_cpu.set_sp(m_sp);
        u64* const regs[] = {&m_cpu.gpr.rcx, &m_cpu.gpr.rdx, &m_cpu.gpr.r8, &m_cpu.gpr.r9};
        usize i = 0;
        for (const u64 arg : args) {
            if (m_x64 && i < 4) *regs[i] = arg;
            else if (m_x64) (void)m_memory.write_u64(m_sp + 0x28 + (i - 4) * 8, arg);
            else (void)m_memory.write_u32(m_sp + 4 + i * 4, static_cast<u32>(arg));
            ++i;
        }
        entry.handler(m_marshaler);
        return static_cast<u32>(m_cpu.gpr.rax);
    }

private:
    GuestMemory& m_memory;
    const bool m_x64;
    const GuestAddr m_sp;
    const u32 m_previous_tid = ThreadManager::get_current_thread_id_static();
    const u32 m_tid = fresh_tid();
    cpu::CpuState m_cpu;
    Marshaler m_marshaler;
};
}  // namespace

class LdrLoaderLockTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr kData = 0x10000;
    static constexpr GuestAddr kStateA = kData + 0x1000;
    static constexpr GuestAddr kCookieA = kData + 0x1010;
    static constexpr GuestAddr kCookieA2 = kData + 0x1020;
    static constexpr GuestAddr kStateB = kData + 0x2000;
    static constexpr GuestAddr kCookieB = kData + 0x2010;
    static constexpr GuestAddr kLoaderCs = kData + 0x3000;
    static constexpr GuestAddr kStackA = kData + 0x8000;
    static constexpr GuestAddr kStackB = kData + 0xC000;

    /// PEB->LoaderLock as teb_setup writes it, bound to the loader lock the
    /// way run.cpp binds the process's. The accelerated critical-section
    /// protocol needs linear guest memory.
    void SetUp() override {
        x64 = GetParam();
        ASSERT_TRUE(memory.enable_linear_reservation(0x1000000));
        ASSERT_TRUE(memory.map_region(kData, 0x10000, MemoryProtection::ReadWrite).is_ok());
        (void)memory.write_u32(kLoaderCs + (x64 ? 0x08 : 0x04), 0xFFFFFFFFu);
        (void)memory.write_u32(kLoaderCs + (x64 ? 0x20 : 0x14), 0x04000000u);
        sections = std::make_unique<CriticalSectionManager>(memory);
        sections->note_bitness(x64);

        registry = std::make_unique<ThunkRegistry>(0x70000000);
        DllExports k32_exports;
        k32_exports.entries.push_back(ExportEntry{"TestFunc", 1, [](Marshaler&) {}});
        ASSERT_TRUE(registry->register_dll("kernel32.dll", std::move(k32_exports)).is_ok());
        DllExports version_exports;
        version_exports.entries.push_back(
            ExportEntry{"GetFileVersionInfoSizeW", 1, [](Marshaler&) {}});
        ASSERT_TRUE(registry->register_dll("version.dll", std::move(version_exports)).is_ok());
        modules = std::make_unique<ModuleManager>(*registry);
        ASSERT_TRUE(modules->loader_mutex().bind_guest_section(*sections, kLoaderCs));
        modules->set_main_module(0x00400000, "C:\\App\\test.exe");
        modules->register_module("kernel32.dll", ModuleManager::KERNEL32_BASE,
                                 "C:\\Windows\\System32\\kernel32.dll");
        mgr.set_module_manager(modules.get());
        exports = make_ntdll_ext_exports(mgr);
        lock_export = find("LdrLockLoaderLock");
        unlock_export = find("LdrUnlockLoaderLock");
        ASSERT_NE(lock_export, nullptr);
        ASSERT_NE(unlock_export, nullptr);
    }

    const ExportEntry* find(std::string_view name) const {
        for (const auto& e : exports.entries) {
            if (e.name == name) return &e;
        }
        return nullptr;
    }

    u32 lock(LdrCaller& caller, u32 flags, GuestAddr state, GuestAddr cookie) {
        return caller.call(*lock_export, {flags, state, cookie});
    }
    u32 unlock(LdrCaller& caller, u32 flags, u64 cookie) {
        return caller.call(*unlock_export, {flags, cookie});
    }
    u64 cookie_at(GuestAddr at) {
        return x64 ? memory.read_u64(at).value() : memory.read_u32(at).value();
    }

    /// Runs @p body on a new host thread with its own LdrCaller.
    template <typename Body>
    void on_other_thread(Body body) {
        std::thread other([&] {
            LdrCaller caller(memory, x64, kStackB);
            body(caller);
        });
        other.join();
    }

    struct CsFields {
        u32 lock_count;
        u32 recursion_count;
        u64 owning_thread;
    };
    CsFields loader_cs() {
        return {memory.read_u32(kLoaderCs + (x64 ? 0x08 : 0x04)).value(),
                memory.read_u32(kLoaderCs + (x64 ? 0x0C : 0x08)).value(),
                x64 ? memory.read_u64(kLoaderCs + 0x10).value()
                    : memory.read_u32(kLoaderCs + 0x0C).value()};
    }
    u32 tid_shift() const { return x64 ? 48u : 16u; }

    bool x64{true};
    GuestMemory memory;
    std::unique_ptr<CriticalSectionManager> sections;
    std::unique_ptr<ThunkRegistry> registry;
    std::unique_ptr<ModuleManager> modules;
    NtdllExtManager mgr;
    DllExports exports;
    const ExportEntry* lock_export{nullptr};
    const ExportEntry* unlock_export{nullptr};
};

// The lock LdrLockLoaderLock takes is the one LoadLibrary serializes on:
// another thread's load of a module not yet loaded waits until
// LdrUnlockLoaderLock (loader_lock_probe held_by=LdrLockLoaderLock
// op=LoadLibrary(not_loaded) blocked=1 done_after_release=1).
TEST_P(LdrLoaderLockTest, HeldLockBlocksLoadLibraryOnAnotherThread) {
    LdrCaller a(memory, x64, kStackA);
    ASSERT_EQ(lock(a, 0, kStateA, kCookieA), nt_status::STATUS_SUCCESS);
    EXPECT_EQ(memory.read_u32(kStateA).value(), kDispositionAcquired);
    const u64 cookie = cookie_at(kCookieA);
    EXPECT_NE(cookie, 0u);

    std::atomic<bool> started{false};
    std::atomic<bool> loaded{false};
    GuestAddr base = 0;
    std::thread loader_thread([&] {
        started = true;
        base = modules->load_library("version.dll");
        loaded = true;
    });
    EXPECT_TRUE(wait_until([&] { return started.load(); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(loaded.load());

    EXPECT_EQ(unlock(a, 0, cookie), nt_status::STATUS_SUCCESS);
    EXPECT_TRUE(wait_until([&] { return loaded.load(); }));
    loader_thread.join();
    EXPECT_NE(base, 0u);
    EXPECT_EQ(base, modules->get_module_handle("version.dll"));
}

// The owner re-enters: a second LdrLockLoaderLock, a TRY_ONLY one and a
// LoadLibrary all succeed on the holding thread, and the lock stays held
// until every LdrLockLoaderLock is matched.
TEST_P(LdrLoaderLockTest, OwnerRecursesAndLoadsUnderItsHold) {
    LdrCaller a(memory, x64, kStackA);
    ASSERT_EQ(lock(a, 0, kStateA, kCookieA), nt_status::STATUS_SUCCESS);
    const u64 first = cookie_at(kCookieA);
    ASSERT_EQ(lock(a, 0, 0, kCookieA2), nt_status::STATUS_SUCCESS);
    const u64 second = cookie_at(kCookieA2);

    ASSERT_EQ(lock(a, kLdrLockTryOnly, kStateA, kCookieA2), nt_status::STATUS_SUCCESS);
    EXPECT_EQ(memory.read_u32(kStateA).value(), kDispositionAcquired);
    const u64 tried = cookie_at(kCookieA2);
    EXPECT_EQ(modules->load_library("kernel32.dll"),
              modules->get_module_handle("kernel32.dll"));

    auto& loader = modules->loader_mutex();
    EXPECT_FALSE(try_lock_from_other_thread(loader));
    EXPECT_EQ(unlock(a, 0, tried), nt_status::STATUS_SUCCESS);
    EXPECT_EQ(unlock(a, 0, second), nt_status::STATUS_SUCCESS);
    EXPECT_FALSE(try_lock_from_other_thread(loader));
    EXPECT_EQ(unlock(a, 0, first), nt_status::STATUS_SUCCESS);
    EXPECT_TRUE(try_lock_from_other_thread(loader));
}

// TRY_ONLY from another thread reports disposition 2 while the lock is held,
// whether LdrLockLoaderLock or the loader itself holds it.
TEST_P(LdrLoaderLockTest, TryOnlyFromAnotherThreadWhileHeld) {
    LdrCaller a(memory, x64, kStackA);
    ASSERT_EQ(lock(a, 0, kStateA, kCookieA), nt_status::STATUS_SUCCESS);
    on_other_thread([&](LdrCaller& b) {
        EXPECT_EQ(lock(b, kLdrLockTryOnly, kStateB, kCookieB), nt_status::STATUS_SUCCESS);
        EXPECT_EQ(memory.read_u32(kStateB).value(), kDispositionNotAcquired);
    });
    EXPECT_EQ(unlock(a, 0, cookie_at(kCookieA)), nt_status::STATUS_SUCCESS);

    auto& loader = modules->loader_mutex();
    loader.lock();
    on_other_thread([&](LdrCaller& b) {
        EXPECT_EQ(lock(b, kLdrLockTryOnly, kStateB, kCookieB), nt_status::STATUS_SUCCESS);
        EXPECT_EQ(memory.read_u32(kStateB).value(), kDispositionNotAcquired);
    });
    loader.unlock();

    on_other_thread([&](LdrCaller& b) {
        ASSERT_EQ(lock(b, kLdrLockTryOnly, kStateB, kCookieB), nt_status::STATUS_SUCCESS);
        EXPECT_EQ(memory.read_u32(kStateB).value(), kDispositionAcquired);
        EXPECT_EQ(unlock(b, 0, cookie_at(kCookieB)), nt_status::STATUS_SUCCESS);
    });
}

// LdrUnlockLoaderLock only releases a hold LdrLockLoaderLock gave the calling
// thread: cookie 0 is a no-op, and an unlock with nothing of the caller's to
// release (no hold, another thread's hold, or only the loader's own hold on
// this thread) fails with STATUS_INVALID_PARAMETER_2 and keeps the lock.
TEST_P(LdrLoaderLockTest, UnlockRejectsCallsWithoutTheirOwnHold) {
    LdrCaller a(memory, x64, kStackA);
    EXPECT_EQ(unlock(a, 0, 0x1234), nt_status::STATUS_INVALID_PARAMETER_2);
    EXPECT_EQ(unlock(a, 0x2, 0x1234), nt_status::STATUS_INVALID_PARAMETER_1);

    ASSERT_EQ(lock(a, 0, kStateA, kCookieA), nt_status::STATUS_SUCCESS);
    const u64 cookie = cookie_at(kCookieA);
    EXPECT_EQ(unlock(a, 0, 0), nt_status::STATUS_SUCCESS);
    auto& loader = modules->loader_mutex();
    EXPECT_FALSE(try_lock_from_other_thread(loader));

    on_other_thread([&](LdrCaller& b) {
        EXPECT_EQ(unlock(b, 0, cookie), nt_status::STATUS_INVALID_PARAMETER_2);
    });
    EXPECT_FALSE(try_lock_from_other_thread(loader));
    EXPECT_EQ(unlock(a, 0, cookie), nt_status::STATUS_SUCCESS);
    EXPECT_TRUE(try_lock_from_other_thread(loader));

    {
        std::lock_guard<LoaderLock> loader_hold(loader);
        EXPECT_EQ(unlock(a, 0, cookie), nt_status::STATUS_INVALID_PARAMETER_2);
        EXPECT_FALSE(try_lock_from_other_thread(loader));
    }
    EXPECT_TRUE(try_lock_from_other_thread(loader));
}

TEST_P(LdrLoaderLockTest, LockValidatesFlagsAndOutputs) {
    LdrCaller a(memory, x64, kStackA);
    EXPECT_EQ(lock(a, 0x4, kStateA, kCookieA), nt_status::STATUS_INVALID_PARAMETER_1);
    EXPECT_EQ(lock(a, kLdrLockTryOnly, 0, kCookieA), nt_status::STATUS_INVALID_PARAMETER_2);
    EXPECT_EQ(lock(a, 0, kStateA, 0), nt_status::STATUS_INVALID_PARAMETER_3);
    EXPECT_TRUE(try_lock_from_other_thread(modules->loader_mutex()));
}

// Without a module manager there is no loader lock to take.
TEST_P(LdrLoaderLockTest, FailsWithoutAModuleManager) {
    NtdllExtManager unwired;
    const DllExports unwired_exports = make_ntdll_ext_exports(unwired);
    const ExportEntry* lock_entry = nullptr;
    const ExportEntry* unlock_entry = nullptr;
    for (const auto& e : unwired_exports.entries) {
        if (e.name == "LdrLockLoaderLock") lock_entry = &e;
        if (e.name == "LdrUnlockLoaderLock") unlock_entry = &e;
    }
    ASSERT_NE(lock_entry, nullptr);
    ASSERT_NE(unlock_entry, nullptr);
    LdrCaller a(memory, x64, kStackA);
    EXPECT_EQ(a.call(*lock_entry, {0, kStateA, kCookieA}), nt_status::STATUS_NOT_IMPLEMENTED);
    EXPECT_EQ(a.call(*unlock_entry, {0, 0x1234}), nt_status::STATUS_NOT_IMPLEMENTED);
}

// =============================================================================
// PEB->LoaderLock is the loader lock (tools/oracle_probe/loader_lock_probe.c,
// loader_lock_probe{32,64}.expected, Windows 10.0.26200; rows quoted below).
// sections->enter/try_enter/leave are kernel32's EnterCriticalSection,
// TryEnterCriticalSection and LeaveCriticalSection on the guest section.
// =============================================================================

namespace {
constexpr u32 kFree = 0xFFFFFFFFu;            // LockCount=0xffffffff
constexpr u32 kHeld = 0xFFFFFFFEu;            // LockCount=0xfffffffe
constexpr u32 kHeldOneWaiter = 0xFFFFFFFAu;   // LockCount=0xfffffffa
}  // namespace

// held_by=EnterCriticalSection op=LoadLibrary(not_loaded) blocked=1
// done_after_release=1.
TEST_P(LdrLoaderLockTest, GuestEnterOfPebLoaderLockBlocksLoadLibrary) {
    LdrCaller a(memory, x64, kStackA);
    sections->enter(kLoaderCs);
    std::atomic<bool> loaded{false};
    GuestAddr base = 0;
    std::thread loader_thread([&] {
        ThreadManager::set_current_thread_id(fresh_tid());
        base = modules->load_library("version.dll");
        loaded = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(loaded.load());
    sections->leave(kLoaderCs);
    EXPECT_TRUE(wait_until([&] { return loaded.load(); }));
    loader_thread.join();
    EXPECT_NE(base, 0u);
    EXPECT_EQ(loader_cs().lock_count, kFree);
    EXPECT_EQ(loader_cs().recursion_count, 0u);
    EXPECT_EQ(loader_cs().owning_thread, 0u);
}

// ldr_held / cs_held rows: the holder's fields, a peer's
// TryEnterCriticalSection=0, a peer's LdrLockLoaderLock(TRY_ONLY)
// status=0 state=2 cookie=0, one EnterCriticalSection waiter, release.
TEST_P(LdrLoaderLockTest, HeldPebLoaderLockFieldsAndPeers) {
    for (const bool via_ldr : {true, false}) {
        SCOPED_TRACE(via_ldr ? "ldr_held" : "cs_held");
        LdrCaller a(memory, x64, kStackA);
        u64 cookie = 0;
        if (via_ldr) {
            ASSERT_EQ(lock(a, 0, kStateA, kCookieA), nt_status::STATUS_SUCCESS);
            cookie = cookie_at(kCookieA);
        } else {
            sections->enter(kLoaderCs);
        }
        EXPECT_EQ(loader_cs().lock_count, kHeld);
        EXPECT_EQ(loader_cs().recursion_count, 1u);
        EXPECT_EQ(loader_cs().owning_thread, a.tid());

        on_other_thread([&](LdrCaller& b) {
            EXPECT_FALSE(sections->try_enter(kLoaderCs));
            (void)memory.write_u32(kStateB, 0x77);
            (void)(x64 ? memory.write_u64(kCookieB, 0xDEADBEEF)
                       : memory.write_u32(kCookieB, 0xDEADBEEF));
            EXPECT_EQ(lock(b, kLdrLockTryOnly, kStateB, kCookieB),
                      nt_status::STATUS_SUCCESS);
            EXPECT_EQ(memory.read_u32(kStateB).value(), kDispositionNotAcquired);
            EXPECT_EQ(cookie_at(kCookieB), 0u);
        });

        std::atomic<bool> entered{false};
        std::thread waiter([&] {
            ThreadManager::set_current_thread_id(fresh_tid());
            sections->enter(kLoaderCs);
            entered = true;
            sections->leave(kLoaderCs);
        });
        EXPECT_TRUE(wait_until([&] { return loader_cs().lock_count == kHeldOneWaiter; }));
        EXPECT_EQ(loader_cs().recursion_count, 1u);
        EXPECT_EQ(loader_cs().owning_thread, a.tid());
        EXPECT_FALSE(entered.load());

        if (via_ldr) {
            EXPECT_EQ(unlock(a, 0, cookie), nt_status::STATUS_SUCCESS);
        } else {
            sections->leave(kLoaderCs);
        }
        EXPECT_TRUE(wait_until([&] { return entered.load(); }));
        waiter.join();
        EXPECT_EQ(loader_cs().lock_count, kFree);
        EXPECT_EQ(loader_cs().recursion_count, 0u);
        EXPECT_EQ(loader_cs().owning_thread, 0u);
    }
}

// self_* rows: one thread mixes both entry points; RecursionCount counts
// both kinds of hold.
TEST_P(LdrLoaderLockTest, SameThreadRecursesAcrossLdrAndCriticalSection) {
    LdrCaller a(memory, x64, kStackA);
    ASSERT_EQ(lock(a, 0, kStateA, kCookieA), nt_status::STATUS_SUCCESS);
    EXPECT_EQ(memory.read_u32(kStateA).value(), kDispositionAcquired);
    const u64 first = cookie_at(kCookieA);
    EXPECT_EQ(loader_cs().recursion_count, 1u);
    EXPECT_EQ(loader_cs().owning_thread, a.tid());
    EXPECT_TRUE(sections->try_enter(kLoaderCs));
    EXPECT_EQ(loader_cs().lock_count, kHeld);
    EXPECT_EQ(loader_cs().recursion_count, 2u);
    sections->leave(kLoaderCs);
    ASSERT_EQ(lock(a, kLdrLockTryOnly, kStateA, kCookieA2), nt_status::STATUS_SUCCESS);
    EXPECT_EQ(memory.read_u32(kStateA).value(), kDispositionAcquired);
    EXPECT_EQ(loader_cs().recursion_count, 2u);
    EXPECT_EQ(unlock(a, 0, cookie_at(kCookieA2)), nt_status::STATUS_SUCCESS);
    EXPECT_EQ(loader_cs().recursion_count, 1u);
    EXPECT_EQ(loader_cs().owning_thread, a.tid());
    EXPECT_EQ(unlock(a, 0, first), nt_status::STATUS_SUCCESS);
    EXPECT_EQ(loader_cs().lock_count, kFree);
    EXPECT_EQ(loader_cs().recursion_count, 0u);
    EXPECT_EQ(loader_cs().owning_thread, 0u);

    // self_cs_plus_ldr: the guest's own Enter, then TRY_ONLY on top of it.
    sections->enter(kLoaderCs);
    ASSERT_EQ(lock(a, kLdrLockTryOnly, kStateA, kCookieA), nt_status::STATUS_SUCCESS);
    EXPECT_EQ(memory.read_u32(kStateA).value(), kDispositionAcquired);
    EXPECT_EQ(loader_cs().lock_count, kHeld);
    EXPECT_EQ(loader_cs().recursion_count, 2u);
    EXPECT_EQ(modules->load_library("version.dll"),
              modules->get_module_handle("version.dll"));
    EXPECT_EQ(unlock(a, 0, cookie_at(kCookieA)), nt_status::STATUS_SUCCESS);
    EXPECT_EQ(loader_cs().lock_count, kHeld);
    EXPECT_EQ(loader_cs().recursion_count, 1u);
    EXPECT_EQ(loader_cs().owning_thread, a.tid());
    EXPECT_FALSE(try_lock_from_other_thread(modules->loader_mutex()));
    sections->leave(kLoaderCs);
    EXPECT_EQ(loader_cs().lock_count, kFree);
    EXPECT_EQ(loader_cs().owning_thread, 0u);
    EXPECT_TRUE(try_lock_from_other_thread(modules->loader_mutex()));
}

// A thread-attach wait for a loader lock the guest holds through
// EnterCriticalSection still leaves on TerminateThread.
TEST_P(LdrLoaderLockTest, GuestHeldLoaderLockWaiterLeavesOnTerminate) {
    LdrCaller a(memory, x64, kStackA);
    sections->enter(kLoaderCs);
    LoaderWaiter waiter(modules->loader_mutex());
    EXPECT_TRUE(wait_until([&] { return waiter.checks.load() > 0; }));
    std::atomic<bool> terminated{false};
    std::thread control([&] {
        ThreadSuspendRegistry::instance().request_terminate(waiter.tid);
        terminated = true;
    });
    const bool in_time = wait_until(
        [&] { return terminated.load() && waiter.left.load(); });
    sections->leave(kLoaderCs);
    control.join();
    waiter.thread.join();
    EXPECT_TRUE(in_time);
    EXPECT_FALSE(waiter.acquired.load());
    EXPECT_EQ(loader_cs().lock_count, kFree);
}

namespace {
struct LdrLockRow {
    const char* row;
    u32 flags;
    bool with_state;
    bool with_cookie;
    u32 status;          // the returned or raised status
    bool raised;
    u32 state_after;     // when with_state
    int cookie_after;    // 0: zero, 1: written (nonzero), when with_cookie
};
}  // namespace

// "lock flags=... state=... cookie=..." rows: both outputs are zeroed first;
// flag 0x1 raises the failure (ExceptionFlags 0x81 on x64, 0x1 on x86,
// no parameters).
TEST_P(LdrLoaderLockTest, LockParameterRows) {
    constexpr u32 kSuccess = nt_status::STATUS_SUCCESS;
    constexpr u32 kP1 = nt_status::STATUS_INVALID_PARAMETER_1;
    constexpr u32 kP2 = nt_status::STATUS_INVALID_PARAMETER_2;
    constexpr u32 kP3 = nt_status::STATUS_INVALID_PARAMETER_3;
    static const LdrLockRow rows[] = {
        {"flags=0 state=0 cookie=1", 0x0, false, true, kSuccess, false, 0, 1},
        {"flags=0 state=1 cookie=0", 0x0, true, false, kP3, false, 0, 0},
        {"flags=0 state=0 cookie=0", 0x0, false, false, kP3, false, 0, 0},
        {"flags=2 state=0 cookie=1", 0x2, false, true, kP2, false, 0, 0},
        {"flags=2 state=1 cookie=0", 0x2, true, false, kP3, false, 0, 0},
        {"flags=2 state=0 cookie=0", 0x2, false, false, kP3, false, 0, 0},
        {"flags=4 state=1 cookie=1", 0x4, true, true, kP1, false, 0, 0},
        {"flags=4 state=0 cookie=0", 0x4, false, false, kP1, false, 0, 0},
        {"flags=0x80000000 state=1 cookie=1", 0x80000000u, true, true, kP1, false, 0, 0},
        {"flags=1 state=1 cookie=1", 0x1, true, true, kSuccess, false, 1, 1},
        {"flags=3 state=1 cookie=1", 0x3, true, true, kSuccess, false, 1, 1},
        {"flags=5 state=1 cookie=1", 0x5, true, true, kP1, true, 0, 0},
        {"flags=3 state=0 cookie=1", 0x3, false, true, kP2, true, 0, 0},
        {"flags=1 state=1 cookie=0", 0x1, true, false, kP3, true, 0, 0},
        {"flags=7 state=1 cookie=1", 0x7, true, true, kP1, true, 0, 0},
    };
    LdrCaller a(memory, x64, kStackA);
    for (const LdrLockRow& row : rows) {
        SCOPED_TRACE(row.row);
        (void)memory.write_u32(kStateA, 0x77);
        (void)(x64 ? memory.write_u64(kCookieA, 0xDEADBEEF)
                   : memory.write_u32(kCookieA, 0xDEADBEEF));
        a.cpu().pending_raise.clear();
        const u32 status = lock(a, row.flags, row.with_state ? kStateA : 0,
                                row.with_cookie ? kCookieA : 0);
        auto& raise = a.cpu().pending_raise;
        EXPECT_EQ(raise.active, row.raised);
        if (row.raised) {
            EXPECT_EQ(raise.code, row.status);
            EXPECT_EQ(raise.flags, x64 ? 0x81u : 0x1u);
            EXPECT_EQ(raise.num_args, 0u);
        } else {
            EXPECT_EQ(status, row.status);
        }
        EXPECT_EQ(memory.read_u32(kStateA).value(),
                  row.with_state ? row.state_after : 0x77u);
        const u64 cookie = cookie_at(kCookieA);
        if (!row.with_cookie) {
            EXPECT_EQ(cookie, 0xDEADBEEFu);
        } else if (row.cookie_after == 0) {
            EXPECT_EQ(cookie, 0u);
        } else {
            EXPECT_NE(cookie, 0u);
            EXPECT_EQ(unlock(a, 0, cookie), kSuccess);
        }
        a.cpu().pending_raise.clear();
    }
    EXPECT_TRUE(try_lock_from_other_thread(modules->loader_mutex()));

    // "unlock flags=... cookie=0" rows.
    EXPECT_EQ(unlock(a, 0x0, 0), kSuccess);
    EXPECT_EQ(unlock(a, 0x1, 0), kSuccess);
    EXPECT_EQ(unlock(a, 0x2, 0), kP1);
    EXPECT_EQ(unlock(a, 0x80000000u, 0), kP1);
    EXPECT_FALSE(a.cpu().pending_raise.active);
    (void)unlock(a, 0x3, 0);
    EXPECT_TRUE(a.cpu().pending_raise.active);
    EXPECT_EQ(a.cpu().pending_raise.code, kP1);
    EXPECT_EQ(a.cpu().pending_raise.flags, x64 ? 0x81u : 0x1u);
    a.cpu().pending_raise.clear();
}

// "cookie tid_shift=48|16 bits_above_tid=0" and the forged/foreign unlock
// rows: only the thread-id field and the bits above it are checked.
TEST_P(LdrLoaderLockTest, CookieRows) {
    constexpr u32 kSuccess = nt_status::STATUS_SUCCESS;
    constexpr u32 kP2 = nt_status::STATUS_INVALID_PARAMETER_2;
    LdrCaller a(memory, x64, kStackA);
    const u32 shift = tid_shift();
    const u64 tid_bits = a.tid() & 0xFFFu;

    ASSERT_EQ(lock(a, 0, kStateA, kCookieA), kSuccess);
    ASSERT_EQ(lock(a, 0, kStateA, kCookieA2), kSuccess);
    const u64 c1 = cookie_at(kCookieA);
    const u64 c2 = cookie_at(kCookieA2);
    EXPECT_EQ(c1 >> shift, tid_bits);
    EXPECT_EQ(c2 >> shift, tid_bits);
    // unlock out_of_order / second: status=0.
    EXPECT_EQ(unlock(a, 0, c1), kSuccess);
    EXPECT_EQ(unlock(a, 0, c2), kSuccess);
    EXPECT_EQ(loader_cs().lock_count, kFree);

    const u64 top = u64{1} << (x64 ? 63 : 31);
    struct ForgedRow {
        const char* row;
        u64 flip;
        bool accepted;
    };
    const ForgedRow forged[] = {
        {"forged_low", 1, true},
        {"forged_tid", u64{1} << shift, false},
        {"forged_above_tid", u64{1} << (shift + 12), false},
        {"forged_top", top, false},
        {"forged_bit16", u64{1} << 16, x64},
        {"forged_bit31", u64{1} << 31, x64},
        {"forged_below_tid", u64{1} << (shift - 1), true},
    };
    for (const ForgedRow& row : forged) {
        SCOPED_TRACE(row.row);
        ASSERT_EQ(lock(a, 0, kStateA, kCookieA), kSuccess);
        const u64 real = cookie_at(kCookieA);
        EXPECT_EQ(unlock(a, 0, real ^ row.flip), row.accepted ? kSuccess : kP2);
        if (!row.accepted) {
            EXPECT_EQ(loader_cs().recursion_count, 1u);
            EXPECT_EQ(loader_cs().owning_thread, a.tid());
            EXPECT_EQ(unlock(a, 0, real), kSuccess);
        }
        EXPECT_EQ(loader_cs().lock_count, kFree);
        EXPECT_EQ(loader_cs().recursion_count, 0u);
    }

    // unlock foreign_thread, flags=1 foreign_thread, flags=1 forged_tid
    // foreign_thread: STATUS_INVALID_PARAMETER_2 returned or raised, lock
    // still the owner's.
    ASSERT_EQ(lock(a, 0, kStateA, kCookieA), kSuccess);
    const u64 real = cookie_at(kCookieA);
    on_other_thread([&](LdrCaller& b) {
        EXPECT_EQ(unlock(b, 0, real), kP2);
        (void)unlock(b, 0x1, real);
        EXPECT_TRUE(b.cpu().pending_raise.active);
        EXPECT_EQ(b.cpu().pending_raise.code, kP2);
        EXPECT_EQ(b.cpu().pending_raise.flags, x64 ? 0x81u : 0x1u);
        b.cpu().pending_raise.clear();
        (void)unlock(b, 0x1, real ^ (u64{1} << shift));
        EXPECT_TRUE(b.cpu().pending_raise.active);
        EXPECT_EQ(b.cpu().pending_raise.code, kP2);
        b.cpu().pending_raise.clear();
    });
    EXPECT_EQ(loader_cs().recursion_count, 1u);
    EXPECT_EQ(loader_cs().owning_thread, a.tid());
    EXPECT_EQ(unlock(a, 0, real), kSuccess);
    EXPECT_EQ(loader_cs().lock_count, kFree);
}

INSTANTIATE_TEST_SUITE_P(Bitness, LdrLoaderLockTest, ::testing::Values(true, false),
                         [](const ::testing::TestParamInfo<bool>& info) {
                             return info.param ? "x64" : "x86";
                         });

// =============================================================================
// Operations on loaded modules while another thread holds the loader lock.
// loader_lock_probe{32,64}.expected (Windows 10.0.26200): with the lock held
// by EnterCriticalSection(PEB->LoaderLock) or by LdrLockLoaderLock, every
// lookup row is "blocked=0 done_after_release=1 ok=1" -- GetModuleHandle,
// GetModuleHandleExW in each flag form, GetProcAddress by name, by ordinal
// and through a forwarder to a loaded DLL, LoadLibrary(Ex) of a loaded DLL,
// LoadLibraryExW AS_DATAFILE / AS_IMAGE_RESOURCE of a DLL that is not loaded
// and the FreeLibrary of that mapping, FreeLibrary(nonfinal),
// LdrGetDllHandle, LdrAddRefDll and LdrGetProcedureAddress -- while
// LoadLibrary(not_loaded) is "blocked=1".
// The ModuleManager calls are the ones kernel32's GetModuleHandleExW,
// LoadLibraryExW and FreeLibrary make.
// =============================================================================

namespace {
enum class HoldKind { EnterCriticalSection, LdrLockLoaderLock };
constexpr GuestAddr kFwdBase = 0x50000000;
constexpr u32 kDontResolveDllReferences = 0x00000001u;  // Learn LoadLibraryExW
constexpr u32 kLoadLibrarySearchSystem32 = 0x00000800u; // Learn LoadLibraryExW
constexpr u32 kLoadLibraryAsDatafile = 0x00000002u;     // Learn LoadLibraryExW
constexpr u32 kLoadLibraryAsImageResource = 0x00000020u; // Learn LoadLibraryExW
constexpr u32 kLdrGetDllHandleExPin = 0x2u;
constexpr u32 kLdrAddRefDllPin = 0x1u;
}  // namespace

class LoadedModuleLookupTest : public LdrLoaderLockTest {
protected:
    static constexpr GuestAddr kNameUs = kData + 0x4000;
    static constexpr GuestAddr kNameChars = kData + 0x4100;
    static constexpr GuestAddr kSymbolAs = kData + 0x4200;
    static constexpr GuestAddr kSymbolChars = kData + 0x4300;
    static constexpr GuestAddr kOut = kData + 0x4400;

    void SetUp() override {
        LdrLoaderLockTest::SetUp();
        if (HasFatalFailure()) return;
        const auto image = build_forwarder_test_dll();
        modules->register_main_module_exports(kFwdBase, "C:\\fwdtest.dll", kFwdBase + 0x2000, 64,
                                              std::span<const u8>(image.data(), image.size()));
        const std::u16string_view name = u"kernel32.dll";
        for (usize i = 0; i < name.size(); ++i) {
            (void)memory.write_u16(kNameChars + i * 2, name[i]);
        }
        write_counted(kNameUs, static_cast<u16>(name.size() * 2), kNameChars);
        const std::string_view symbol = "TestFunc";
        for (usize i = 0; i < symbol.size(); ++i) {
            (void)memory.write_u8(kSymbolChars + i, static_cast<u8>(symbol[i]));
        }
        write_counted(kSymbolAs, static_cast<u16>(symbol.size()), kSymbolChars);
        test_func = modules->get_proc_address(ModuleManager::KERNEL32_BASE, "TestFunc");
        ASSERT_NE(test_func, 0u);
    }
    void TearDown() override { release(); }

    /// UNICODE_STRING / ANSI_STRING: Length, MaximumLength, Buffer.
    void write_counted(GuestAddr at, u16 length, GuestAddr buffer) {
        (void)memory.write_u16(at, length);
        (void)memory.write_u16(at + 2, length);
        if (x64) (void)memory.write_u64(at + 8, buffer);
        else (void)memory.write_u32(at + 4, static_cast<u32>(buffer));
    }

    /// Takes the PEB loader lock on a thread of its own, the way the probe's
    /// holder does, until release().
    void hold(HoldKind how) {
        m_holder = std::thread([this, how] {
            LdrCaller c(memory, x64, kStackB);
            u64 cookie = 0;
            if (how == HoldKind::EnterCriticalSection) {
                sections->enter(kLoaderCs);
            } else {
                (void)lock(c, 0, kStateB, kCookieB);
                cookie = cookie_at(kCookieB);
            }
            m_held = true;
            (void)wait_until([this] { return m_release.load(); }, std::chrono::seconds(120));
            if (how == HoldKind::EnterCriticalSection) sections->leave(kLoaderCs);
            else (void)unlock(c, 0, cookie);
        });
        ASSERT_TRUE(wait_until([this] { return m_held.load(); }));
    }
    void release() {
        m_release = true;
        if (m_holder.joinable()) m_holder.join();
    }

    /// Whether @p op, run on another guest thread, finished within the
    /// watchdog while the lock is held. One that waits for the lock instead
    /// fails here after 5 s; the hold is then dropped so it can finish.
    template <typename Op>
    bool completes_while_held(Op op) {
        std::atomic<bool> done{false};
        std::thread worker([&] {
            LdrCaller c(memory, x64, kStackA);
            op(c);
            done = true;
        });
        const bool finished = wait_until([&] { return done.load(); }, std::chrono::seconds(5));
        if (!finished) release();
        worker.join();
        return finished;
    }

    u32 kernel32_refs() {
        return modules->get_module_info_by_handle(ModuleManager::KERNEL32_BASE)->ref_count;
    }
    u64 out_ptr() { return x64 ? memory.read_u64(kOut).value() : memory.read_u32(kOut).value(); }

    void lookups_complete_while_held(HoldKind how);

    GuestAddr test_func{0};
    std::thread m_holder;
    std::atomic<bool> m_held{false};
    std::atomic<bool> m_release{false};
};

void LoadedModuleLookupTest::lookups_complete_while_held(HoldKind how) {
    const ExportEntry* get_dll_handle = find("LdrGetDllHandle");
    const ExportEntry* get_dll_handle_ex = find("LdrGetDllHandleEx");
    const ExportEntry* add_ref = find("LdrAddRefDll");
    const ExportEntry* get_procedure = find("LdrGetProcedureAddress");
    ASSERT_TRUE(get_dll_handle && get_dll_handle_ex && add_ref && get_procedure);
    constexpr GuestAddr k32 = ModuleManager::KERNEL32_BASE;
    u32 refs = kernel32_refs();
    hold(how);

    // GetModuleHandleW, and GetModuleHandleExW(UNCHANGED_REFCOUNT) by name
    // and FROM_ADDRESS: lookups only.
    EXPECT_TRUE(completes_while_held([&](LdrCaller&) {
        EXPECT_EQ(modules->get_module_handle("kernel32.dll"), k32);
        const auto hit = modules->module_for_address(kFwdBase + 0x1000);
        ASSERT_NE(hit.info, nullptr);
        EXPECT_EQ(hit.info->base_address, kFwdBase);
    }));
    EXPECT_EQ(kernel32_refs(), refs);
    // GetModuleHandleExW(0) by name and FROM_ADDRESS: one reference each.
    EXPECT_TRUE(completes_while_held([&](LdrCaller&) {
        EXPECT_TRUE(modules->acquire_module_reference(modules->get_module_handle("kernel32.dll"),
                                                      false));
        EXPECT_TRUE(modules->acquire_module_reference(
            modules->module_for_address(kFwdBase + 0x1000).info->base_address, false));
    }));
    EXPECT_EQ(kernel32_refs(), ++refs);
    EXPECT_EQ(modules->get_module_info_by_handle(kFwdBase)->ref_count, 2u);
    // GetProcAddress by name, by ordinal, and through fwdtest's forwarders to
    // kernel32 (the first one records fwdtest's reference on kernel32).
    EXPECT_TRUE(completes_while_held([&](LdrCaller&) {
        EXPECT_EQ(modules->get_proc_address(k32, "TestFunc"), test_func);
        EXPECT_EQ(modules->get_proc_address_by_ordinal(k32, 1), test_func);
        EXPECT_EQ(modules->get_proc_address(kFwdBase, "ForwardedFunc"), test_func);
        EXPECT_EQ(modules->get_proc_address_by_ordinal(kFwdBase, 2), test_func);
    }));
    EXPECT_EQ(kernel32_refs(), ++refs);
    // LoadLibrary(Ex)W of the loaded kernel32: by name, by full path, with
    // DONT_RESOLVE_DLL_REFERENCES and with LOAD_LIBRARY_SEARCH_SYSTEM32.
    EXPECT_TRUE(completes_while_held([&](LdrCaller&) {
        EXPECT_EQ(modules->load_library("kernel32.dll"), k32);
        EXPECT_EQ(modules->load_library("C:\\Windows\\System32\\kernel32.dll"), k32);
        EXPECT_EQ(modules->load_library("KERNEL32", kDontResolveDllReferences), k32);
        EXPECT_EQ(modules->load_library("kernel32.dll", kLoadLibrarySearchSystem32), k32);
    }));
    EXPECT_EQ(kernel32_refs(), refs += 4);
    // FreeLibrary of references that are not the last ones.
    EXPECT_TRUE(completes_while_held([&](LdrCaller&) {
        EXPECT_TRUE(modules->free_library(k32));
        EXPECT_TRUE(modules->free_library(kFwdBase));
    }));
    EXPECT_EQ(kernel32_refs(), --refs);
    EXPECT_EQ(modules->get_module_info_by_handle(kFwdBase)->ref_count, 1u);
    // LdrGetDllHandle (no reference), LdrGetDllHandleEx(0) and LdrAddRefDll(0)
    // (one each), LdrGetProcedureAddress by name and by ordinal.
    EXPECT_TRUE(completes_while_held([&](LdrCaller& c) {
        EXPECT_EQ(c.call(*get_dll_handle, {0, 0, kNameUs, kOut}), nt_status::STATUS_SUCCESS);
        EXPECT_EQ(out_ptr(), k32);
        EXPECT_EQ(c.call(*get_dll_handle_ex, {0, 0, 0, kNameUs, kOut}),
                  nt_status::STATUS_SUCCESS);
        EXPECT_EQ(out_ptr(), k32);
        EXPECT_EQ(c.call(*add_ref, {0, k32}), nt_status::STATUS_SUCCESS);
        EXPECT_EQ(c.call(*get_procedure, {k32, kSymbolAs, 0, kOut}), nt_status::STATUS_SUCCESS);
        EXPECT_EQ(out_ptr(), test_func);
        EXPECT_EQ(c.call(*get_procedure, {k32, 0, 1, kOut}), nt_status::STATUS_SUCCESS);
        EXPECT_EQ(out_ptr(), test_func);
    }));
    EXPECT_EQ(kernel32_refs(), refs += 2);
    // GetModuleHandleExW(PIN), LdrGetDllHandleEx(PIN) and LdrAddRefDll(PIN).
    EXPECT_TRUE(completes_while_held([&](LdrCaller& c) {
        EXPECT_TRUE(modules->acquire_module_reference(k32, true));
        EXPECT_EQ(c.call(*get_dll_handle_ex, {kLdrGetDllHandleExPin, 0, 0, kNameUs, kOut}),
                  nt_status::STATUS_SUCCESS);
        EXPECT_EQ(c.call(*add_ref, {kLdrAddRefDllPin, kFwdBase}), nt_status::STATUS_SUCCESS);
    }));
    EXPECT_TRUE(modules->get_module_info_by_handle(k32)->pinned);
    EXPECT_TRUE(modules->get_module_info_by_handle(kFwdBase)->pinned);

    // LoadLibrary of a DLL that is not loaded still waits for the lock.
    std::atomic<bool> loaded{false};
    GuestAddr base = 0;
    std::thread loader_thread([&] {
        ThreadManager::set_current_thread_id(fresh_tid());
        base = modules->load_library("version.dll");
        loaded = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(loaded.load());
    release();
    EXPECT_TRUE(wait_until([&] { return loaded.load(); }));
    loader_thread.join();
    EXPECT_NE(base, 0u);
    EXPECT_EQ(loader_cs().lock_count, kFree);
}

TEST_P(LoadedModuleLookupTest, LoadedModuleOperationsCompleteWhileCriticalSectionHeld) {
    lookups_complete_while_held(HoldKind::EnterCriticalSection);
}

TEST_P(LoadedModuleLookupTest, LoadedModuleOperationsCompleteWhileLdrLockHeld) {
    lookups_complete_while_held(HoldKind::LdrLockLoaderLock);
}

// LoadLibraryExW(not_loaded,AS_DATAFILE) and (not_loaded,AS_IMAGE_RESOURCE)
// rows, held either way: "blocked=0 done_after_release=1 ok=1", where ok is
// the probe's op_load_datafile_new -- LoadLibraryExW("wtsapi32.dll") returns
// a handle with a low tag bit set and FreeLibrary of it succeeds.
TEST_P(LoadedModuleLookupTest, NotLoadedDataFileMappingsCompleteWhileLoaderLockHeld) {
    char root_template[] = "/tmp/vitreo_loader_lock_datafile_XXXXXX";
    const char* root_c = ::mkdtemp(root_template);
    ASSERT_NE(root_c, nullptr);
    const std::filesystem::path root = root_c;
    std::filesystem::create_directories(root / "Windows" / "System32");
    write_test_file(root / "Windows" / "System32" / "wtsapi32.dll",
                    build_notification_test_dll(x64));
    capsule::Vfs vfs;
    ASSERT_TRUE(
        vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root.string())).is_ok());
    modules->attach_dynamic_loader(memory, vfs, x64);

    for (const HoldKind how : {HoldKind::EnterCriticalSection, HoldKind::LdrLockLoaderLock}) {
        SCOPED_TRACE(how == HoldKind::EnterCriticalSection ? "EnterCriticalSection"
                                                           : "LdrLockLoaderLock");
        m_held = false;
        m_release = false;
        hold(how);
        for (const u32 flags : {kLoadLibraryAsDatafile, kLoadLibraryAsImageResource}) {
            SCOPED_TRACE(flags);
            GuestAddr handle = 0;
            EXPECT_TRUE(completes_while_held([&](LdrCaller&) {
                handle = modules->load_as_data_file("wtsapi32.dll", flags);
                ASSERT_NE(handle, 0u);
                EXPECT_NE(handle & 3u, 0u);
                EXPECT_TRUE(modules->is_data_file_handle(handle));
                const auto mz = memory.read_u16(handle & ~GuestAddr{3});
                ASSERT_TRUE(mz.is_ok());
                EXPECT_EQ(mz.value(), 0x5A4Du);
                EXPECT_TRUE(modules->free_library(handle));
            }));
            EXPECT_FALSE(modules->is_data_file_handle(handle));
            EXPECT_EQ(modules->get_module_handle("wtsapi32.dll"), 0u);
        }
        release();
        EXPECT_EQ(loader_cs().lock_count, kFree);
    }
    std::filesystem::remove_all(root);
}

// A GetModuleHandleEx racing the FreeLibrary of the last reference either
// takes a reference on the live module or does not find it; with one, the
// module stays usable until that reference is freed, and no reference
// (fwdtest2's forwarder edge on kernel32 included) outlives the module.
TEST_P(LoadedModuleLookupTest, GetModuleHandleExRacingLastFreeLibraryKeepsCountsConsistent) {
    constexpr GuestAddr kRaceBase = 0x51000000;
    const auto image = build_forwarder_test_dll();
    const u32 refs = kernel32_refs();
    for (int round = 0; round < 200; ++round) {
        modules->register_main_module_exports(kRaceBase, "C:\\race\\fwdtest2.dll",
                                              kRaceBase + 0x2000, 64,
                                              std::span<const u8>(image.data(), image.size()));
        std::atomic<bool> go{false};
        bool usable = true;
        std::thread racer([&] {
            ThreadManager::set_current_thread_id(fresh_tid());
            while (!go.load()) std::this_thread::yield();
            const GuestAddr base = modules->get_module_handle("fwdtest2.dll");
            if (base == 0 || !modules->acquire_module_reference(base, false)) return;
            const ModuleInfo* info = modules->get_module_info_by_handle(base);
            usable = info != nullptr && info->ref_count >= 1u &&
                     modules->get_proc_address(base, "ForwardedFunc") == test_func &&
                     modules->load_library("fwdtest2.dll") == base &&
                     modules->free_library(base) && modules->free_library(base);
        });
        go = true;
        EXPECT_TRUE(modules->free_library(kRaceBase)) << round;
        racer.join();
        EXPECT_TRUE(usable) << round;
        EXPECT_EQ(modules->get_module_handle("fwdtest2.dll"), 0u) << round;
        EXPECT_EQ(modules->get_module_info_by_handle(kRaceBase), nullptr) << round;
        EXPECT_EQ(kernel32_refs(), refs) << round;
        if (HasFailure()) break;
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, LoadedModuleLookupTest, ::testing::Values(true, false),
                         [](const ::testing::TestParamInfo<bool>& info) {
                             return info.param ? "x64" : "x86";
                         });
