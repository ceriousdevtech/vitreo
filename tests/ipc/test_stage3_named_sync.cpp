// SPDX-License-Identifier: LGPL-2.1-only
// Stage 3: cross-process named sync objects (event/mutex/semaphore) backed by
// shm, consumed lock-free via atomics. The module is self-contained (it uses
// shm_open directly), so these tests run regardless of the VITREO_IPC gate.

#include <gtest/gtest.h>

#include <sys/proc.h>
#include <sys/proc_info.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <libproc.h>

#include "ipc/named_sync.hpp"
#include "ipc/ipc_gate.hpp"
#include "core/sync/ntsync.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"

#include <vitreo/wait_trace.hpp>

using namespace vitreo;
using namespace vitreo::ipc;

namespace {
constexpr u32 kSynchronize = 0x00100000u;

/// Reap @p pid. A child still running after @p limit is killed and reported
/// as 102: a waiter parked forever on a lost wake fails the test instead of
/// hanging the suite.
int reap_with_watchdog(pid_t pid,
                       std::chrono::seconds limit = std::chrono::seconds(10)) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    int status = 0;
    for (;;) {
        const pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : 100;
        if (r < 0) return 101;
        if (std::chrono::steady_clock::now() >= deadline) {
            ::kill(pid, SIGKILL);
            (void)::waitpid(pid, &status, 0);
            return 102;
        }
        ::usleep(5 * 1000);
    }
}

std::string unique_name(const char* stem) {
    return std::string("Global\\") + stem + "_" + std::to_string(::getpid());
}
} // namespace

TEST(Stage3NamedSync, CrossProcessManualEventReleasesWaiter) {
    const std::string name = "Global\\vtm_evt_" + std::to_string(::getpid());
    auto ev = SharedSyncObject::create_or_open(name, SyncKind::Event,
                                               /*manual=*/1, /*initial=*/0, /*create=*/true);
    ASSERT_NE(ev, nullptr);

    pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        auto cev = SharedSyncObject::create_or_open(name, SyncKind::Event, 0, 0, /*create=*/false);
        if (!cev) _exit(10);
        SharedSyncObject* arr[1] = {cev.get()};
        u32 r = wait_set(arr, 1, /*wait_all=*/false, /*timeout=*/5000, /*tid=*/2);
        _exit(r == ntsync::WAIT_OBJECT_0 ? 0 : 11);
    }

    usleep(200 * 1000);   // ensure child is waiting
    ev->set_event();      // signal across processes

    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0) << "child step " << WEXITSTATUS(status);
}

TEST(Stage3NamedSync, AutoResetEventConsumedByExactlyOne) {
    const std::string name = "Global\\vtm_auto_" + std::to_string(::getpid());
    auto ev = SharedSyncObject::create_or_open(name, SyncKind::Event, /*manual=*/0, /*initial=*/1, true);
    ASSERT_NE(ev, nullptr);
    SharedSyncObject* arr[1] = {ev.get()};
    // First wait consumes the signal; second times out.
    EXPECT_EQ(wait_set(arr, 1, false, 0, 1), ntsync::WAIT_OBJECT_0);
    EXPECT_EQ(wait_set(arr, 1, false, 0, 1), ntsync::WAIT_TIMEOUT);
}

TEST(Stage3NamedSync, SemaphoreCountsAcrossWaits) {
    const std::string name = "Global\\vtm_sem_" + std::to_string(::getpid());
    auto s = SharedSyncObject::create_or_open(name, SyncKind::Semaphore, /*init=*/2, /*max=*/4, true);
    ASSERT_NE(s, nullptr);
    SharedSyncObject* arr[1] = {s.get()};
    EXPECT_EQ(wait_set(arr, 1, false, 0, 1), ntsync::WAIT_OBJECT_0);  // 2->1
    EXPECT_EQ(wait_set(arr, 1, false, 0, 1), ntsync::WAIT_OBJECT_0);  // 1->0
    EXPECT_EQ(wait_set(arr, 1, false, 0, 1), ntsync::WAIT_TIMEOUT);   // 0
    std::int32_t prev = -1;
    EXPECT_TRUE(s->release_semaphore(1, &prev));
    EXPECT_EQ(prev, 0);
    EXPECT_EQ(wait_set(arr, 1, false, 0, 1), ntsync::WAIT_OBJECT_0);  // 1->0
}

TEST(Stage3NamedSync, MutexMutualExclusion) {
    const std::string name = "Global\\vtm_mtx_" + std::to_string(::getpid());
    auto m = SharedSyncObject::create_or_open(name, SyncKind::Mutex, /*owner=*/0, /*tid=*/0, true);
    ASSERT_NE(m, nullptr);
    SharedSyncObject* arr[1] = {m.get()};
    EXPECT_EQ(wait_set(arr, 1, false, 0, /*tid=*/5), ntsync::WAIT_OBJECT_0);  // tid5 acquires
    // A different tid cannot acquire while held.
    EXPECT_EQ(wait_set(arr, 1, false, 0, /*tid=*/6), ntsync::WAIT_TIMEOUT);
    EXPECT_TRUE(m->release_mutex(5));
    EXPECT_EQ(wait_set(arr, 1, false, 0, /*tid=*/6), ntsync::WAIT_OBJECT_0);  // now free
}

TEST(Stage3NamedSync, ZombieProcessDoesNotKeepNamedMutexAlive) {
    // Learn CreateMutex: the mutex object is destroyed when its last handle
    // is closed, and process termination closes handles. A worker that
    // _exit's becomes a Darwin zombie until waitpid; that must not keep the
    // name visible (ERROR_ALREADY_EXISTS) for the next CreateMutex.
    const std::string name = "Global\\vtm_zombie_mtx_" +
                             std::to_string(::getpid());
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        auto owned = SharedSyncObject::create_or_open(
            name, SyncKind::Mutex, /*owner=*/1, /*tid=*/1, /*create=*/true);
        if (!owned || !owned->was_created()) _exit(10);
        _exit(0);
    }

    int waited = 0;
    while (waited < 50) {
        proc_bsdinfo info {};
        const int n = ::proc_pidinfo(child, PROC_PIDTBSDINFO, 0, &info,
                                     static_cast<int>(sizeof(info)));
        if (n == static_cast<int>(sizeof(info)) && info.pbi_status == SZOMB) {
            break;
        }
        ::usleep(10 * 1000);
        ++waited;
    }

    auto recreated = SharedSyncObject::create_or_open(
        name, SyncKind::Mutex, /*owner=*/0, /*tid=*/0, /*create=*/true);
    ASSERT_NE(recreated, nullptr);
    EXPECT_TRUE(recreated->was_created());

    int status = 0;
    EXPECT_EQ(::waitpid(child, &status, 0), child);
}

TEST(Stage3NamedSync, DeadProcessOwnerIsAcquiredAsAbandoned) {
    const std::string name = "Global\\vtm_abandoned_" +
                             std::to_string(::getpid());
    auto observer = SharedSyncObject::create_or_open(
        name, SyncKind::Mutex, /*owner=*/0, /*tid=*/0, true);
    ASSERT_NE(observer, nullptr);

    pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        auto owner = SharedSyncObject::create_or_open(
            name, SyncKind::Mutex, 0, 0, false);
        if (!owner) _exit(10);
        SharedSyncObject* child_arr[1] = {owner.get()};
        if (wait_set(child_arr, 1, false, 0, 17) !=
            ntsync::WAIT_OBJECT_0) {
            _exit(11);
        }
        _exit(0);  // Deliberately leave the mutex owned.
    }

    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0) << "child step " << WEXITSTATUS(status);

    SharedSyncObject* arr[1] = {observer.get()};
    EXPECT_EQ(wait_set(arr, 1, false, 1000, /*tid=*/23),
              ntsync::WAIT_ABANDONED_0);
    EXPECT_TRUE(observer->release_mutex(23));
    EXPECT_EQ(wait_set(arr, 1, false, 0, /*tid=*/24),
              ntsync::WAIT_OBJECT_0);
}

TEST(Stage3NamedSync, ExplicitThreadAbandonmentIsReportedOnce) {
    const std::string name = "Global\\vtm_thread_abandoned_" +
                             std::to_string(::getpid());
    auto mutex = SharedSyncObject::create_or_open(
        name, SyncKind::Mutex, /*owner=*/0, /*tid=*/0, true);
    ASSERT_NE(mutex, nullptr);
    SharedSyncObject* arr[1] = {mutex.get()};

    ASSERT_EQ(wait_set(arr, 1, false, 0, /*tid=*/31),
              ntsync::WAIT_OBJECT_0);
    ASSERT_TRUE(mutex->abandon_mutex(31));
    EXPECT_EQ(wait_set(arr, 1, false, 0, /*tid=*/32),
              ntsync::WAIT_ABANDONED_0);
    ASSERT_TRUE(mutex->release_mutex(32));
    EXPECT_EQ(wait_set(arr, 1, false, 0, /*tid=*/33),
              ntsync::WAIT_OBJECT_0);
}

// handles_waits_probe wfmo_all_abandoned_at{1,2}_of3 and _at1_at2: a
// wait-all over shared objects that takes abandoned mutexes returns 0x80,
// never 0x80 + the mutex's index.
TEST(Stage3NamedSync, SharedWaitAllWithAbandonedMutexReturnsAbandoned0) {
    const std::string base = "Global\\vtm_all_abandoned_" +
                             std::to_string(::getpid());
    auto ev = SharedSyncObject::create_or_open(
        base + "_ev", SyncKind::Event, /*manual=*/1, /*initial=*/1, true);
    auto m1 = SharedSyncObject::create_or_open(
        base + "_m1", SyncKind::Mutex, /*owner=*/0, /*tid=*/0, true);
    auto m2 = SharedSyncObject::create_or_open(
        base + "_m2", SyncKind::Mutex, /*owner=*/0, /*tid=*/0, true);
    ASSERT_NE(ev, nullptr);
    ASSERT_NE(m1, nullptr);
    ASSERT_NE(m2, nullptr);
    auto abandon = [](SharedSyncObject* m) {
        SharedSyncObject* one[1] = {m};
        ASSERT_EQ(wait_set(one, 1, false, 0, /*tid=*/41),
                  ntsync::WAIT_OBJECT_0);
        ASSERT_TRUE(m->abandon_mutex(41));
    };

    abandon(m1.get());
    SharedSyncObject* at1[2] = {ev.get(), m1.get()};
    EXPECT_EQ(wait_set(at1, 2, true, 0, /*tid=*/42), ntsync::WAIT_ABANDONED_0);
    ASSERT_TRUE(m1->release_mutex(42));

    abandon(m1.get());
    abandon(m2.get());
    SharedSyncObject* at12[3] = {ev.get(), m1.get(), m2.get()};
    EXPECT_EQ(wait_set(at12, 3, true, 0, /*tid=*/42), ntsync::WAIT_ABANDONED_0);
    ASSERT_TRUE(m1->release_mutex(42));
    ASSERT_TRUE(m2->release_mutex(42));
    EXPECT_EQ(wait_set(at12, 3, true, 0, /*tid=*/42), ntsync::WAIT_OBJECT_0);
    ASSERT_TRUE(m1->release_mutex(42));
    ASSERT_TRUE(m2->release_mutex(42));
}

// Full SyncManager path: a named event created in one process and opened in
// another shares one shm object; SetEvent releases the peer's wait.
TEST(Stage3NamedSync, SyncManagerCrossProcessEvent) {
    if (!ipc::ipc_enabled()) GTEST_SKIP() << "disabled by VITREO_IPC=0";
    const std::string name = "Global\\vtm_smevt_" + std::to_string(::getpid());

    winapi::HandleTable ph;
    winapi::SyncManager psm(ph);
    winapi::Handle hev = psm.create_event(/*manual=*/true, /*initial=*/false, name);
    ASSERT_NE(hev, winapi::NULL_HANDLE);

    pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        winapi::HandleTable ch;
        winapi::SyncManager csm(ch);
        winapi::Handle chev =
            csm.open_event(/*SYNCHRONIZE=*/0x00100000, name);
        if (chev == winapi::NULL_HANDLE) _exit(10);
        u32 r = csm.wait_for_single_object(chev, 5000);
        _exit(r == winapi::WAIT_OBJECT_0 ? 0 : 11);
    }

    usleep(200 * 1000);
    psm.set_event(hev);
    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0) << "child step " << WEXITSTATUS(status);
}

TEST(Stage3NamedSync, SyncManagerCrossProcessOpenMutex) {
    if (!ipc::ipc_enabled()) GTEST_SKIP() << "disabled by VITREO_IPC=0";
    const std::string name = "Global\\vtm_smmx_" + std::to_string(::getpid());

    winapi::HandleTable ph;
    winapi::SyncManager psm(ph);
    winapi::Handle hmx = psm.create_mutex(/*initial_owner=*/false, name);
    ASSERT_NE(hmx, winapi::NULL_HANDLE);

    pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        winapi::HandleTable ch;
        winapi::SyncManager csm(ch);
        winapi::Handle cmx =
            csm.open_mutex(name, /*SYNCHRONIZE=*/0x00100000u, false);
        if (cmx == winapi::NULL_HANDLE) _exit(10);
        u32 r = csm.wait_for_single_object(cmx, 0);
        _exit(r == winapi::WAIT_OBJECT_0 ? 0 : 11);
    }

    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0) << "child step " << WEXITSTATUS(status);
}

// Learn WaitForMultipleObjects, wait-any: the wait returns when any one object
// is signaled. A set of a process-local event and a named event shared with
// another process parks with no timeout, so only the peer's SetEvent can end
// it; a lost wake leaves the child parked until the watchdog kills it.
TEST(Stage3NamedSync, MixedWaitAnyWakesOnCrossProcessSetEvent) {
    if (!ipc::ipc_enabled()) GTEST_SKIP() << "disabled by VITREO_IPC=0";
    const std::string name = unique_name("vtm_mixany");
    winapi::HandleTable ph;
    winapi::SyncManager psm(ph);
    const winapi::Handle hev =
        psm.create_event(/*manual=*/false, /*initial=*/false, name);
    ASSERT_NE(hev, winapi::NULL_HANDLE);

    const pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        winapi::HandleTable ch;
        winapi::SyncManager csm(ch);
        const winapi::Handle shared = csm.open_event(kSynchronize, name);
        const winapi::Handle local = csm.create_event(true, false, "");
        if (shared == winapi::NULL_HANDLE || local == winapi::NULL_HANDLE) {
            _exit(10);
        }
        const winapi::Handle set[2] = {local, shared};
        if (csm.wait_for_multiple_objects(2, set, false, winapi::INFINITE_WAIT) !=
            winapi::WAIT_OBJECT_0 + 1) {
            _exit(11);
        }
        // Auto-reset: that wait took the signal.
        if (csm.wait_for_single_object(shared, 0) != winapi::WAIT_TIMEOUT) {
            _exit(12);
        }
        _exit(0);
    }

    ::usleep(200 * 1000);
    EXPECT_TRUE(psm.set_event(hev));
    EXPECT_EQ(reap_with_watchdog(pid), 0);
}

// Several named events and nothing local: the waiter sleeps until one is
// signaled. A waiter that polls them gives up its core hundreds of times in
// the 400 ms the peer takes to answer.
TEST(Stage3NamedSync, WaitOnSeveralSharedObjectsSleepsUntilOneIsSignaled) {
    if (!ipc::ipc_enabled()) GTEST_SKIP() << "disabled by VITREO_IPC=0";
    for (const bool wait_all : {false, true}) {
        SCOPED_TRACE(wait_all);
        const std::string first = unique_name("vtm_several1");
        const std::string second = unique_name("vtm_several2");
        winapi::HandleTable ph;
        winapi::SyncManager psm(ph);
        const winapi::Handle h1 = psm.create_event(/*manual=*/false, /*initial=*/wait_all, first);
        const winapi::Handle h2 = psm.create_event(/*manual=*/false, /*initial=*/false, second);
        ASSERT_NE(h1, winapi::NULL_HANDLE);
        ASSERT_NE(h2, winapi::NULL_HANDLE);

        const pid_t pid = fork();
        ASSERT_GE(pid, 0);
        if (pid == 0) {
            winapi::HandleTable ch;
            winapi::SyncManager csm(ch);
            const winapi::Handle set[2] = {csm.open_event(kSynchronize, first),
                                           csm.open_event(kSynchronize, second)};
            if (set[0] == winapi::NULL_HANDLE || set[1] == winapi::NULL_HANDLE) _exit(10);
            struct rusage before{}, after{};
            (void)getrusage(RUSAGE_SELF, &before);
            const u32 got = csm.wait_for_multiple_objects(2, set, wait_all, winapi::INFINITE_WAIT);
            (void)getrusage(RUSAGE_SELF, &after);
            if (got != winapi::WAIT_OBJECT_0 + (wait_all ? 0 : 1)) _exit(11);
            // Auto-reset: the wait took the signals.
            if (csm.wait_for_single_object(set[1], 0) != winapi::WAIT_TIMEOUT) _exit(12);
            if (csm.wait_for_single_object(set[0], 0) != winapi::WAIT_TIMEOUT) _exit(13);
            _exit(after.ru_nvcsw - before.ru_nvcsw < 40 ? 0 : 14);
        }
        ::usleep(400 * 1000);
        EXPECT_TRUE(psm.set_event(h2));
        EXPECT_EQ(reap_with_watchdog(pid), 0);
    }
}

// Learn WaitForMultipleObjects, wait-all: the wait returns when every object
// is signaled. The local half is already signaled; the peer's SetEvent on the
// shared half is the only thing that can complete the parked wait.
TEST(Stage3NamedSync, MixedWaitAllWakesOnCrossProcessSetEvent) {
    if (!ipc::ipc_enabled()) GTEST_SKIP() << "disabled by VITREO_IPC=0";
    const std::string name = unique_name("vtm_mixall");
    winapi::HandleTable ph;
    winapi::SyncManager psm(ph);
    const winapi::Handle hev =
        psm.create_event(/*manual=*/true, /*initial=*/false, name);
    ASSERT_NE(hev, winapi::NULL_HANDLE);

    const pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        winapi::HandleTable ch;
        winapi::SyncManager csm(ch);
        const winapi::Handle shared = csm.open_event(kSynchronize, name);
        const winapi::Handle local = csm.create_event(false, true, "");
        if (shared == winapi::NULL_HANDLE || local == winapi::NULL_HANDLE) {
            _exit(10);
        }
        const winapi::Handle set[2] = {local, shared};
        if (csm.wait_for_multiple_objects(2, set, true, winapi::INFINITE_WAIT) !=
            winapi::WAIT_OBJECT_0) {
            _exit(11);
        }
        // The auto-reset local event was taken with the set.
        if (csm.wait_for_single_object(local, 0) != winapi::WAIT_TIMEOUT) {
            _exit(12);
        }
        _exit(0);
    }

    ::usleep(200 * 1000);
    EXPECT_TRUE(psm.set_event(hev));
    EXPECT_EQ(reap_with_watchdog(pid), 0);
}

// Learn WaitForMultipleObjects: a wait-all "does not modify the states of the
// specified objects until the states of all objects have been set to
// signaled". A timed-out mixed wait-all leaves every local and shared object
// as it found it; once all are signaled one wait takes them all.
TEST(Stage3NamedSync, MixedWaitAllConsumesNothingUntilAllAreSignaled) {
    if (!ipc::ipc_enabled()) GTEST_SKIP() << "disabled by VITREO_IPC=0";
    winapi::HandleTable table;
    winapi::SyncManager sm(table);
    const winapi::Handle shared =
        sm.create_event(false, false, unique_name("vtm_partial"));
    const winapi::Handle local_ev = sm.create_event(false, true, "");
    const winapi::Handle local_sem = sm.create_semaphore(1, 1, "");
    ASSERT_NE(shared, winapi::NULL_HANDLE);
    ASSERT_NE(local_ev, winapi::NULL_HANDLE);
    ASSERT_NE(local_sem, winapi::NULL_HANDLE);
    const winapi::Handle set[3] = {local_ev, local_sem, shared};

    EXPECT_EQ(sm.wait_for_multiple_objects(3, set, true, 30), winapi::WAIT_TIMEOUT);
    EXPECT_EQ(sm.wait_for_single_object(local_ev, 0), winapi::WAIT_OBJECT_0);
    EXPECT_EQ(sm.wait_for_single_object(local_sem, 0), winapi::WAIT_OBJECT_0);

    EXPECT_TRUE(sm.set_event(shared));
    EXPECT_EQ(sm.wait_for_multiple_objects(3, set, true, 30), winapi::WAIT_TIMEOUT);
    EXPECT_EQ(sm.wait_for_single_object(shared, 0), winapi::WAIT_OBJECT_0);

    EXPECT_TRUE(sm.set_event(local_ev));
    EXPECT_TRUE(sm.release_semaphore(local_sem, 1, nullptr));
    EXPECT_TRUE(sm.set_event(shared));
    EXPECT_EQ(sm.wait_for_multiple_objects(3, set, true, 0), winapi::WAIT_OBJECT_0);
    for (const winapi::Handle h : set) {
        EXPECT_EQ(sm.wait_for_single_object(h, 0), winapi::WAIT_TIMEOUT);
    }

    // Signaled one by one while the wait is parked: the last arrival
    // completes it.
    std::thread signaller([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        EXPECT_TRUE(sm.set_event(shared));
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        EXPECT_TRUE(sm.set_event(local_ev));
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        EXPECT_TRUE(sm.release_semaphore(local_sem, 1, nullptr));
    });
    EXPECT_EQ(sm.wait_for_multiple_objects(3, set, true, 10000),
              winapi::WAIT_OBJECT_0);
    signaller.join();
    for (const winapi::Handle h : set) {
        EXPECT_EQ(sm.wait_for_single_object(h, 0), winapi::WAIT_TIMEOUT);
    }
}

// A named mutex whose owning process died is abandoned (Learn: the next wait
// acquires it and reports WAIT_ABANDONED). A mixed wait-all that times out on
// its local half must leave that abandonment for the wait that completes,
// which returns 0x80 although the mutex is at index 1 (handles_waits_probe
// wfmo_all_abandoned_index1 and wfmo_all_abandoned_at{1,2}_of3).
TEST(Stage3NamedSync, MixedWaitAllKeepsAbandonmentUntilItCompletes) {
    if (!ipc::ipc_enabled()) GTEST_SKIP() << "disabled by VITREO_IPC=0";
    const std::string name = unique_name("vtm_mix_abandon");
    winapi::HandleTable table;
    winapi::SyncManager sm(table);
    const winapi::Handle hmx = sm.create_mutex(/*initial_owner=*/false, name);
    ASSERT_NE(hmx, winapi::NULL_HANDLE);

    const pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        auto owner = SharedSyncObject::create_or_open(
            name, SyncKind::Mutex, 0, 0, /*create=*/false);
        if (!owner) _exit(10);
        SharedSyncObject* arr[1] = {owner.get()};
        if (wait_set(arr, 1, false, 0, 17) != ntsync::WAIT_OBJECT_0) _exit(11);
        _exit(0);  // Deliberately leave the mutex owned.
    }
    ASSERT_EQ(reap_with_watchdog(pid), 0);

    const winapi::Handle local = sm.create_event(true, false, "");
    ASSERT_NE(local, winapi::NULL_HANDLE);
    const winapi::Handle set[2] = {local, hmx};
    EXPECT_EQ(sm.wait_for_multiple_objects(2, set, true, 30), winapi::WAIT_TIMEOUT);
    EXPECT_TRUE(sm.set_event(local));
    EXPECT_EQ(sm.wait_for_multiple_objects(2, set, true, 0), winapi::WAIT_ABANDONED);
    EXPECT_TRUE(sm.release_mutex(hmx));
    EXPECT_EQ(sm.wait_for_multiple_objects(2, set, true, 0), winapi::WAIT_OBJECT_0);
    EXPECT_TRUE(sm.release_mutex(hmx));
}

// No process signals a named mutex when its owner process dies, yet the
// mutex becomes abandoned and acquirable. A mixed wait-any parked on it must
// still notice and acquire it with WAIT_ABANDONED + its index.
TEST(Stage3NamedSync, MixedWaitAnyAcquiresMutexOfProcessThatDies) {
    if (!ipc::ipc_enabled()) GTEST_SKIP() << "disabled by VITREO_IPC=0";
    const std::string name = unique_name("vtm_mix_owner_dies");
    winapi::HandleTable table;
    winapi::SyncManager sm(table);
    const winapi::Handle hmx = sm.create_mutex(/*initial_owner=*/false, name);
    ASSERT_NE(hmx, winapi::NULL_HANDLE);
    int ready[2] = {-1, -1};
    ASSERT_EQ(::pipe(ready), 0);

    const pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        auto owner = SharedSyncObject::create_or_open(
            name, SyncKind::Mutex, 0, 0, /*create=*/false);
        if (!owner) _exit(10);
        SharedSyncObject* arr[1] = {owner.get()};
        if (wait_set(arr, 1, false, 0, 17) != ntsync::WAIT_OBJECT_0) _exit(11);
        const char c = 'x';
        if (::write(ready[1], &c, 1) != 1) _exit(12);
        ::usleep(150 * 1000);
        _exit(0);  // Dies owning the mutex.
    }
    ::close(ready[1]);
    char c = 0;
    ASSERT_EQ(::read(ready[0], &c, 1), 1);
    ::close(ready[0]);

    const winapi::Handle local = sm.create_event(true, false, "");
    ASSERT_NE(local, winapi::NULL_HANDLE);
    const winapi::Handle set[2] = {local, hmx};
    EXPECT_EQ(sm.wait_for_multiple_objects(2, set, false, 10000),
              winapi::WAIT_ABANDONED + 1);
    EXPECT_TRUE(sm.release_mutex(hmx));
    EXPECT_EQ(reap_with_watchdog(pid), 0);
}

// Learn WaitForMultipleObjectsEx: with bAlertable TRUE the wait also returns
// WAIT_IO_COMPLETION when the system queues a user APC to the thread, and a
// wait-all modifies no object until all are signaled. Both a local set and a
// set spanning a cross-process object park with no timeout; only the APC can
// end them.
TEST(Stage3NamedSync, AlertableWaitAllEndsOnApcWithoutConsuming) {
    winapi::HandleTable table;
    winapi::SyncManager sm(table);
    std::atomic<int> pending{0};
    std::atomic<int> ran{0};
    sm.set_alertable_apc_drain([&] {
        if (pending.exchange(0) == 0) return false;
        ++ran;
        return true;
    });
    const winapi::Handle sem = sm.create_semaphore(1, 1, "");
    const winapi::Handle gate = sm.create_event(true, false, "");
    ASSERT_NE(sem, winapi::NULL_HANDLE);
    ASSERT_NE(gate, winapi::NULL_HANDLE);
    std::vector<std::vector<winapi::Handle>> sets{{sem, gate}};
    if (ipc::ipc_enabled()) {
        const winapi::Handle shared =
            sm.create_event(true, true, unique_name("vtm_alert_all"));
        ASSERT_NE(shared, winapi::NULL_HANDLE);
        sets.push_back({sem, shared, gate});
    }

    constexpr u32 kTid = 0x7100;
    for (const auto& set : sets) {
        std::atomic<bool> finished{false};
        std::atomic<u32> result{0};
        const int ran_before = ran.load();
        std::thread waiter([&] {
            winapi::ThreadManager::set_current_thread_id(kTid);
            result = sm.wait_for_multiple_objects_alertable(
                static_cast<u32>(set.size()), set.data(), true,
                winapi::INFINITE_WAIT);
            finished = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        // Re-queued until delivered: the waiter's APC event exists only once
        // it has entered the wait.
        const auto give_up =
            std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!finished && std::chrono::steady_clock::now() < give_up) {
            pending = 1;
            sm.note_apc_queued(kTid);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (!finished) {
            std::fprintf(stderr, "alertable wait-all never saw its APC\n");
            std::abort();
        }
        waiter.join();
        pending = 0;
        EXPECT_EQ(result.load(), winapi::WAIT_IO_COMPLETION);
        EXPECT_EQ(ran.load(), ran_before + 1);
        // The APC took nothing from the set.
        EXPECT_EQ(sm.wait_for_single_object(sem, 0), winapi::WAIT_OBJECT_0);
        EXPECT_TRUE(sm.release_semaphore(sem, 1, nullptr));
    }

    // An APC already queued wins over a satisfiable set (handles_waits_probe
    // wfsoex_signaled_0_alertable_apc_pending), and the set stays untouched.
    EXPECT_TRUE(sm.set_event(gate));
    const winapi::Handle ready[2] = {sem, gate};
    pending = 1;
    EXPECT_EQ(sm.wait_for_multiple_objects_alertable(2, ready, true, 0),
              winapi::WAIT_IO_COMPLETION);
    EXPECT_EQ(sm.wait_for_multiple_objects_alertable(2, ready, true, 0),
              winapi::WAIT_OBJECT_0);
    EXPECT_EQ(sm.wait_for_single_object(sem, 0), winapi::WAIT_TIMEOUT);
    EXPECT_EQ(sm.wait_for_multiple_objects_alertable(2, ready, true, 20),
              winapi::WAIT_TIMEOUT);
    sm.set_alertable_apc_drain({});
}

// Many threads parked INFINITE on sets that mix a process-local and a named
// (shared) semaphore, wait-any and wait-all, while producers release both
// kinds. Nothing re-probes on a timer, so a lost wake leaves a waiter parked
// for good and the watchdog aborts rather than hanging the suite. Every unit
// released is taken exactly once.
TEST(Stage3NamedSync, MixedWaitStressNeverLosesAWake) {
    if (!ipc::ipc_enabled()) GTEST_SKIP() << "disabled by VITREO_IPC=0";
    constexpr int kAnyWorkers = 8;
    constexpr int kAllWorkers = 4;
    constexpr int kProducers = 4;
    constexpr int kItems = 1000;
    constexpr int kTotal = kProducers * kItems;
    constexpr i32 kMax = 1 << 20;
    winapi::HandleTable table;
    winapi::SyncManager sm(table);
    const winapi::Handle any_local = sm.create_semaphore(0, kMax, "");
    const winapi::Handle any_shared =
        sm.create_semaphore(0, kMax, unique_name("vtm_stress_any"));
    const winapi::Handle all_local = sm.create_semaphore(0, kMax, "");
    const winapi::Handle all_shared =
        sm.create_semaphore(0, kMax, unique_name("vtm_stress_all"));
    for (const winapi::Handle h : {any_local, any_shared, all_local, all_shared}) {
        ASSERT_NE(h, winapi::NULL_HANDLE);
    }
    const winapi::Handle any_set[2] = {any_local, any_shared};
    const winapi::Handle all_set[2] = {all_local, all_shared};

    std::atomic<u64> progress{0};
    std::atomic<bool> done{false};
    std::thread watchdog([&] {
        u64 last = progress.load();
        auto last_change = std::chrono::steady_clock::now();
        while (!done.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            const u64 now = progress.load();
            if (now != last) {
                last = now;
                last_change = std::chrono::steady_clock::now();
            } else if (std::chrono::steady_clock::now() - last_change >
                       std::chrono::seconds(10)) {
                std::fprintf(stderr, "mixed wait stress wedged after %llu waits\n",
                             static_cast<unsigned long long>(now));
                std::abort();
            }
        }
    });

    std::atomic<int> any_taken{0};
    std::atomic<int> all_taken{0};
    std::atomic<int> failures{0};
    std::vector<std::thread> workers;
    for (int w = 0; w < kAnyWorkers + kAllWorkers; ++w) {
        const bool all = w >= kAnyWorkers;
        workers.emplace_back([&, w, all] {
            winapi::ThreadManager::set_current_thread_id(0x5000u + static_cast<u32>(w));
            std::atomic<int>& taken = all ? all_taken : any_taken;
            for (;;) {
                const u32 r = sm.wait_for_multiple_objects(
                    2, all ? all_set : any_set, all, winapi::INFINITE_WAIT);
                const bool ok = all ? r == winapi::WAIT_OBJECT_0
                                    : (r == winapi::WAIT_OBJECT_0 ||
                                       r == winapi::WAIT_OBJECT_0 + 1);
                if (!ok) {
                    ++failures;
                    return;
                }
                progress.fetch_add(1);
                // The last kWorkers units are one stop unit per worker.
                if (taken.fetch_add(1) >= kTotal) return;
            }
        });
    }
    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([&, p] {
            winapi::ThreadManager::set_current_thread_id(0x6000u + static_cast<u32>(p));
            for (int i = 0; i < kItems; ++i) {
                const bool local_first = ((i + p) & 1) != 0;
                if (!sm.release_semaphore(local_first ? any_local : any_shared,
                                          1, nullptr)) {
                    ++failures;
                }
                if (!sm.release_semaphore(local_first ? all_local : all_shared,
                                          1, nullptr)) {
                    ++failures;
                }
                if ((i & 7) == 0) std::this_thread::yield();
                if (!sm.release_semaphore(local_first ? all_shared : all_local,
                                          1, nullptr)) {
                    ++failures;
                }
            }
        });
    }
    for (auto& t : producers) t.join();
    for (int w = 0; w < kAnyWorkers; ++w) {
        EXPECT_TRUE(sm.release_semaphore((w & 1) ? any_local : any_shared, 1, nullptr));
    }
    for (int w = 0; w < kAllWorkers; ++w) {
        EXPECT_TRUE(sm.release_semaphore(all_local, 1, nullptr));
        EXPECT_TRUE(sm.release_semaphore(all_shared, 1, nullptr));
    }
    for (auto& t : workers) t.join();
    done = true;
    watchdog.join();

    EXPECT_EQ(failures.load(), 0);
    EXPECT_EQ(any_taken.load(), kTotal + kAnyWorkers);
    EXPECT_EQ(all_taken.load(), kTotal + kAllWorkers);
    for (const winapi::Handle h : {any_local, any_shared, all_local, all_shared}) {
        EXPECT_EQ(sm.wait_for_single_object(h, 0), winapi::WAIT_TIMEOUT);
    }
}

// A recording of waits (vitreo/wait_trace.hpp) says which object a thread
// waited for and that the wait timed out, alone and together with a local one.
TEST(Stage3NamedSync, RecordedWaitNamesItsObjectAndItsTimeout) {
    namespace trace = vitreo::diagnostics::wait_trace;
    const std::string name = unique_name("vitreo_s3_traced");
    const auto shared = SharedSyncObject::create_or_open(name, SyncKind::Event, 0, 0, true);
    ASSERT_NE(shared, nullptr);
    const std::string path = "/tmp/vitreo-s3-trace." + std::to_string(::getpid());
    std::vector<char> data;
    u32 events = 0;
    // Two waits on one object in a row are one event; its end is the last's.
    // Not when this thread lost its core for 50 us between them: then again.
    for (int attempt = 0; attempt < 20 && events != 1; ++attempt) {
        trace::start_for_testing();
        shared->park_until_changed(shared->wake_generation(), 3'000'000);
        WakeSlot slot;
        slot.park(slot.load(), 3'000'000, shared->trace_key());
        ASSERT_TRUE(trace::stop_for_testing(path.c_str()));

        data.clear();
        if (std::FILE* const file = std::fopen(path.c_str(), "rb")) {
            char part[4096];
            for (usize n = 0; (n = std::fread(part, 1, sizeof(part), file)) != 0;) {
                data.insert(data.end(), part, part + n);
            }
            std::fclose(file);
        }
        ::unlink(path.c_str());
        // One thread: header 40 bytes, thread header 152, its events, the names.
        ASSERT_GT(data.size(), 192u);
        std::memcpy(&events, data.data() + 40 + 4, sizeof(events));
        ASSERT_GE(events, 1u);
    }
    trace::Event event;
    std::memcpy(&event, data.data() + 192, sizeof(event));
    EXPECT_EQ(event.kind, trace::Kind::SharedObject);
    EXPECT_EQ(event.object, shared->trace_key());
    EXPECT_EQ(event.end, trace::End::TimedOut);
    EXPECT_EQ(events, 1u);
    const std::string names(data.begin() + 192 + static_cast<std::ptrdiff_t>(events * sizeof(event)),
                            data.end());
    EXPECT_NE(names.find(name), std::string::npos);
}
