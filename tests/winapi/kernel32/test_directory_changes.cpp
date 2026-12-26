/// @file test_directory_changes.cpp
/// @brief ReadDirectoryChangesW tracking: record translation, layout, request
///        completion, and real FSEvents end to end; FindFirstChangeNotification
///        subscriptions over the same service.
///
/// Expected values: tools/oracle_probe/read_dir_changes_probe{32,64}.expected
/// (identical on both bitnesses).

#include <gtest/gtest.h>
#include <capsule/vfs/host_filesystem.hpp>
#include <capsule/vfs/vfs.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/common/hid_sdk.generated.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/kernel32/filesystem/directory_changes.hpp>
#include <winapi/system/ntdll/io/file.hpp>
#include <winapi/kernel32/kernel32_ext.hpp>
#include <winapi/system/ntdll/sync/sync.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <unistd.h>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::dirchange;

namespace {

constexpr u32 kAllFilters = 0x15F;   // the probe's ALL_FILTERS

HostEvent created(const std::string& name, bool dir = false) {
    HostEvent e; e.relative = name; e.created = true; e.exists_now = true; e.is_directory = dir; return e;
}
HostEvent removed(const std::string& name, bool dir = false) {
    HostEvent e; e.relative = name; e.removed = true; e.exists_now = false; e.is_directory = dir; return e;
}
HostEvent modified(const std::string& name) {
    HostEvent e; e.relative = name; e.content_modified = true; e.exists_now = true; return e;
}
HostEvent renamed(const std::string& name, bool exists) {
    HostEvent e; e.relative = name; e.renamed = true; e.exists_now = exists; return e;
}

std::vector<Record> run(std::vector<HostEvent> events, bool subtree = false, u32 filter = kAllFilters) {
    std::vector<std::string> added;
    return translate(events, subtree, filter, added);
}

}  // namespace

TEST(DirectoryChangesTranslate, OperationsMatchWindowsRecords) {
    EXPECT_EQ(run({created("a.txt")}), (std::vector<Record>{{1, "a.txt"}}));
    EXPECT_EQ(run({modified("a.txt")}), (std::vector<Record>{{3, "a.txt"}}));
    EXPECT_EQ(run({renamed("a.txt", false), renamed("b.txt", true)}),
              (std::vector<Record>{{4, "a.txt"}, {5, "b.txt"}}));
    EXPECT_EQ(run({removed("b.txt")}), (std::vector<Record>{{2, "b.txt"}}));
    EXPECT_EQ(run({created("sub", true)}), (std::vector<Record>{{1, "sub"}}));
    EXPECT_EQ(run({removed("sub", true)}), (std::vector<Record>{{2, "sub"}}));
}

TEST(DirectoryChangesTranslate, SubtreeAndFilters) {
    // Without bWatchSubtree a change inside "sub" is not reported at all.
    EXPECT_TRUE(run({created("sub/x.txt")}).empty());
    EXPECT_EQ(run({created("sub/x.txt")}, true), (std::vector<Record>{{1, "sub\\x.txt"}}));
    EXPECT_EQ(run({removed("sub/x.txt")}, true), (std::vector<Record>{{2, "sub\\x.txt"}}));
    // FILE_NAME only: directories and modifications are filtered out.
    EXPECT_TRUE(run({created("sub", true)}, false, FILE_NOTIFY_CHANGE_FILE_NAME).empty());
    EXPECT_TRUE(run({modified("a.txt")}, false, FILE_NOTIFY_CHANGE_FILE_NAME).empty());
    EXPECT_TRUE(run({created("a.txt")}, false, FILE_NOTIFY_CHANGE_LAST_WRITE).empty());
}

TEST(DirectoryChangesTranslate, HostQuirks) {
    // FSEvents keeps "created" on later events for the same path: one ADDED.
    std::vector<std::string> added;
    HostEvent write = created("a.txt");
    write.content_modified = true;
    EXPECT_EQ(translate({created("a.txt")}, false, kAllFilters, added),
              (std::vector<Record>{{1, "a.txt"}}));
    EXPECT_EQ(translate({write}, false, kAllFilters, added), (std::vector<Record>{{3, "a.txt"}}));
    // A rename whose source left the tree: the target is ADDED; a source
    // without a target is REMOVED.
    EXPECT_EQ(run({renamed("in.txt", true)}), (std::vector<Record>{{1, "in.txt"}}));
    EXPECT_EQ(run({renamed("out.txt", false)}), (std::vector<Record>{{2, "out.txt"}}));
    // Created and already gone: both are reported.
    HostEvent flash = created("tmp.txt");
    flash.exists_now = false;
    EXPECT_EQ(run({flash}), (std::vector<Record>{{1, "tmp.txt"}, {2, "tmp.txt"}}));
    // A path that existed before tracking began is not "added".
    HostEvent old = created("old.txt");
    old.born_after_start = false;
    EXPECT_TRUE(run({old}).empty());
}

TEST(DirectoryChangesSerialize, LayoutMatchesWindows) {
    // Probe "create": bytes=22 [1 a.txt next=0]; "rename": bytes=46, next=24.
    auto one = serialize({{1, "a.txt"}}, 8192);
    ASSERT_TRUE(one);
    EXPECT_EQ(one->size(), 22u);
    auto two = serialize({{4, "a.txt"}, {5, "b.txt"}}, 8192);
    ASSERT_TRUE(two);
    EXPECT_EQ(two->size(), 46u);
    u32 next = 0, action = 0, length = 0;
    std::memcpy(&next, two->data(), 4);
    std::memcpy(&action, two->data() + 4, 4);
    std::memcpy(&length, two->data() + 8, 4);
    EXPECT_EQ(next, 24u);
    EXPECT_EQ(action, 4u);
    EXPECT_EQ(length, 10u);
    EXPECT_EQ((*two)[12], 'a');
    std::memcpy(&next, two->data() + 24, 4);
    EXPECT_EQ(next, 0u);
    // Probe "tiny buffer (8 bytes)": does not fit.
    EXPECT_FALSE(serialize({{1, "a.txt"}}, 8));
}

namespace {

struct Completed {
    u32 bytes = 0, status = 0, error = 0;
    GuestAddr overlapped = 0;
};

class DirectoryChangeServiceTest : public ::testing::Test {
protected:
    static constexpr GuestAddr BUF = 0x10000;

    void SetUp() override {
        ASSERT_TRUE(memory.map_region(BUF, 0x10000, MemoryProtection::ReadWrite).is_ok());
    }

    DirectoryChangeService::Request request(GuestAddr overlapped, u32 length = 4096) {
        DirectoryChangeService::Request r;
        r.handle = 0x40;
        r.buffer = BUF;
        r.length = length;
        r.filter = kAllFilters;
        r.overlapped = overlapped;
        return r;
    }

    GuestMemory memory;
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<Completed> completed;
    DirectoryChangeService service{memory, DirectoryChangeService::Completion{
        [this](u32, u32 bytes, GuestAddr ov, bool, u32 status, u32 error) {
            std::lock_guard lock(mutex);
            completed.push_back({bytes, status, error, ov});
            cv.notify_all();
        },
        nullptr}};
};

}  // namespace

TEST_F(DirectoryChangeServiceTest, CompletesBuffersOverflowsCancelsAndCloses) {
    ASSERT_TRUE(service.start(request(0x100)));
    EXPECT_TRUE(completed.empty()) << "pending until a change";
    service.deliver(0x40, {created("a.txt")});
    ASSERT_EQ(completed.size(), 1u);
    EXPECT_EQ(completed[0].bytes, 22u);
    EXPECT_EQ(completed[0].status, 0u);

    // Changes while nothing is pending complete the next request at once.
    service.deliver(0x40, {modified("a.txt"), renamed("a.txt", false), renamed("b.txt", true)});
    ASSERT_TRUE(service.start(request(0x200)));
    ASSERT_EQ(completed.size(), 2u);
    EXPECT_EQ(completed[1].bytes, 24u + 24u + 22u);

    // More than the first call's buffer: 0 bytes, STATUS_NOTIFY_ENUM_DIR.
    std::vector<HostEvent> many;
    for (int i = 0; i < 300; ++i) many.push_back(created("many_" + std::to_string(i) + ".txt"));
    service.deliver(0x40, many);
    ASSERT_TRUE(service.start(request(0x300)));
    ASSERT_EQ(completed.size(), 3u);
    EXPECT_EQ(completed[2].bytes, 0u);
    EXPECT_EQ(completed[2].status, STATUS_NOTIFY_ENUM_DIR);
    EXPECT_EQ(completed[2].error, ERROR_NOTIFY_ENUM_DIR);

    // A request buffer too small for the records: also ENUM_DIR.
    ASSERT_TRUE(service.start(request(0x400, 8)));
    service.deliver(0x40, {created("c.txt")});
    ASSERT_EQ(completed.size(), 4u);
    EXPECT_EQ(completed[3].status, STATUS_NOTIFY_ENUM_DIR);

    // CancelIoEx: STATUS_CANCELLED / ERROR_OPERATION_ABORTED.
    ASSERT_TRUE(service.start(request(0x500)));
    EXPECT_EQ(service.cancel(0x40, 0x999, 0), 0u) << "a different OVERLAPPED";
    EXPECT_EQ(service.cancel(0x40, 0x500, 0), 1u);
    ASSERT_EQ(completed.size(), 5u);
    EXPECT_EQ(completed[4].status, STATUS_CANCELLED);
    EXPECT_EQ(completed[4].error, ERROR_OPERATION_ABORTED);

    // CloseHandle: STATUS_NOTIFY_CLEANUP, 0 bytes.
    ASSERT_TRUE(service.start(request(0x600)));
    service.close(0x40);
    ASSERT_EQ(completed.size(), 6u);
    EXPECT_EQ(completed[5].status, STATUS_NOTIFY_CLEANUP);
    EXPECT_EQ(completed[5].bytes, 0u);
}

TEST_F(DirectoryChangeServiceTest, SynchronousRequestBlocksUntilAChange) {
    u32 bytes = 0;
    u32 status = 0xFFFFFFFFu;
    std::thread waiter([&] { status = service.wait(request(0), bytes); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    service.deliver(0x40, {created("a.txt")});
    waiter.join();
    EXPECT_EQ(status, 0u);
    EXPECT_EQ(bytes, 22u);
    EXPECT_EQ(memory.read_u32(BUF + 4).value_or(0), 1u);
}

// Real host events: FSEvents on a temporary directory.
TEST_F(DirectoryChangeServiceTest, HostFileEventsReachAPendingRequest) {
    char templ[] = "/tmp/vitreo_rdcw_XXXXXX";
    const std::string dir = ::mkdtemp(templ);
    auto r = request(0x100);
    r.host_directory = dir;
    ASSERT_TRUE(service.start(r));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));   // stream warm-up
    std::ofstream(dir + "/hello.txt") << "";
    std::unique_lock lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return !completed.empty(); }))
        << "no FSEvents notification within 5 s";
    lock.unlock();
    EXPECT_EQ(completed[0].status, 0u);
    ASSERT_GE(completed[0].bytes, 12u);
    EXPECT_EQ(memory.read_u32(BUF + 4).value_or(0), 1u) << "FILE_ACTION_ADDED";
    EXPECT_EQ(memory.read_u16(BUF + 12).value_or(0), u'h');
    service.close(0x40);
    std::filesystem::remove_all(dir);
}

// FindFirstChangeNotification / FindNextChangeNotification subscriptions.
// https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-findfirstchangenotificationw
// https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-findnextchangenotification
namespace {

class ChangeNotificationTest : public DirectoryChangeServiceTest {
protected:
    void SetUp() override {
        DirectoryChangeServiceTest::SetUp();
        char templ[] = "/tmp/vitreo_ffcn_XXXXXX";
        ASSERT_NE(::mkdtemp(templ), nullptr);
        dir = templ;
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    /// Subscribe @p key; its set() calls land in calls[key] (true = signal).
    void subscribe(u32 key, u32 filter, bool subtree = false) {
        ASSERT_TRUE(service.subscribe(key, dir, subtree, filter, [this, key](bool signalled) {
            std::lock_guard lock(calls_mutex);
            calls[key].push_back(signalled);
        }));
    }
    std::vector<bool> take(u32 key) {
        std::lock_guard lock(calls_mutex);
        return std::exchange(calls[key], {});
    }

    std::string dir;
    std::mutex calls_mutex;
    std::map<u32, std::vector<bool>> calls;
};

HostEvent metadata(const std::string& name) {
    HostEvent e; e.relative = name; e.metadata_modified = true; e.exists_now = true; return e;
}

}  // namespace

TEST_F(ChangeNotificationTest, SignalsOnlyForChangesInTheFilter) {
    subscribe(0x100, FILE_NOTIFY_CHANGE_FILE_NAME);
    subscribe(0x104, FILE_NOTIFY_CHANGE_DIR_NAME);
    subscribe(0x108, FILE_NOTIFY_CHANGE_SIZE);
    subscribe(0x10C, FILE_NOTIFY_CHANGE_LAST_WRITE);
    subscribe(0x110, FILE_NOTIFY_CHANGE_ATTRIBUTES);
    const std::vector<bool> signalled{true};

    // A write changes size and last-write time, not names or attributes.
    for (u32 key : {0x100u, 0x104u, 0x108u, 0x10Cu, 0x110u}) {
        service.deliver_notification(key, {modified("a.txt")});
    }
    EXPECT_TRUE(take(0x100).empty()) << "FILE_NAME: a write is not a name change";
    EXPECT_TRUE(take(0x104).empty()) << "DIR_NAME: a write is not a name change";
    EXPECT_EQ(take(0x108), signalled) << "SIZE";
    EXPECT_EQ(take(0x10C), signalled) << "LAST_WRITE";
    EXPECT_TRUE(take(0x110).empty()) << "ATTRIBUTES: a write is not an attribute change";
    for (u32 key : {0x100u, 0x104u, 0x108u, 0x10Cu, 0x110u}) EXPECT_TRUE(service.rearm(key));
    for (u32 key : {0x100u, 0x104u, 0x108u, 0x10Cu, 0x110u}) (void)take(key);

    // Creating a file is a file-name change only.
    for (u32 key : {0x100u, 0x104u, 0x108u, 0x10Cu, 0x110u}) {
        service.deliver_notification(key, {created("b.txt")});
    }
    EXPECT_EQ(take(0x100), signalled) << "FILE_NAME";
    EXPECT_TRUE(take(0x104).empty()) << "DIR_NAME: b.txt is a file";
    EXPECT_TRUE(take(0x108).empty());
    EXPECT_TRUE(take(0x10C).empty());

    // Creating a directory is a directory-name change.
    service.deliver_notification(0x104, {created("sub", true)});
    EXPECT_EQ(take(0x104), signalled) << "DIR_NAME";

    // An attribute change.
    service.deliver_notification(0x110, {metadata("a.txt")});
    EXPECT_EQ(take(0x110), signalled) << "ATTRIBUTES";
    for (u32 key : {0x100u, 0x104u, 0x108u, 0x10Cu, 0x110u}) service.unsubscribe(key);
}

TEST_F(ChangeNotificationTest, WatchSubtreeControlsChangesBelowTheDirectory) {
    subscribe(0x100, FILE_NOTIFY_CHANGE_FILE_NAME, /*subtree=*/false);
    subscribe(0x104, FILE_NOTIFY_CHANGE_FILE_NAME, /*subtree=*/true);
    service.deliver_notification(0x100, {created("sub/x.txt")});
    service.deliver_notification(0x104, {created("sub/x.txt")});
    EXPECT_TRUE(take(0x100).empty()) << "bWatchSubtree FALSE: only the directory itself";
    EXPECT_EQ(take(0x104), std::vector<bool>{true}) << "bWatchSubtree TRUE";
    service.unsubscribe(0x100);
    service.unsubscribe(0x104);
}

TEST_F(ChangeNotificationTest, FindNextRearmsAndAChangeBetweenWaitsSatisfiesTheNext) {
    subscribe(0x100, FILE_NOTIFY_CHANGE_FILE_NAME);
    service.deliver_notification(0x100, {created("a.txt")});
    EXPECT_EQ(take(0x100), std::vector<bool>{true}) << "first change signals";
    // Not re-armed yet: the change is recorded, the handle is not signalled
    // again.
    service.deliver_notification(0x100, {created("b.txt")});
    EXPECT_TRUE(take(0x100).empty());
    // FindNextChangeNotification: the recorded change satisfies the next wait.
    ASSERT_TRUE(service.rearm(0x100));
    EXPECT_EQ(take(0x100), std::vector<bool>{true});
    // Nothing since: FindNext leaves the handle unsignalled until a change.
    ASSERT_TRUE(service.rearm(0x100));
    EXPECT_EQ(take(0x100), std::vector<bool>{false});
    service.deliver_notification(0x100, {created("c.txt")});
    EXPECT_EQ(take(0x100), std::vector<bool>{true});
    service.unsubscribe(0x100);
}

TEST_F(ChangeNotificationTest, CloseStopsDelivery) {
    subscribe(0x100, FILE_NOTIFY_CHANGE_FILE_NAME);
    service.unsubscribe(0x100);
    service.deliver_notification(0x100, {created("a.txt")});
    EXPECT_TRUE(take(0x100).empty());
    EXPECT_FALSE(service.rearm(0x100)) << "FindNext on a closed handle fails";
    EXPECT_FALSE(service.rearm(0x200)) << "never a change-notification handle";
}

TEST_F(ChangeNotificationTest, NoSignalRunsAfterUnsubscribeReturns) {
    std::atomic<bool> unsubscribed{false};
    std::atomic<bool> late{false};
    std::atomic<bool> stop{false};
    ASSERT_TRUE(service.subscribe(0x100, dir, false, FILE_NOTIFY_CHANGE_FILE_NAME, [&](bool) {
        if (unsubscribed.load()) late.store(true);
    }));
    std::thread feeder([&] {
        for (u32 i = 0; !stop.load(); ++i) {
            service.deliver_notification(0x100, {i % 2 == 0 ? created("f") : removed("f")});
            if (i % 2 == 0) (void)service.rearm(0x100);
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    service.unsubscribe(0x100);
    unsubscribed.store(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    stop.store(true);
    feeder.join();
    EXPECT_FALSE(late.load());
}

TEST_F(DirectoryChangeServiceTest, ManagerDestructionCompletesPendingWatch) {
    char path[] = "/tmp/vitreo_rdcw_shutdown_XXXXXX";
    ASSERT_NE(::mkdtemp(path), nullptr);
    const auto cleanup = [](const char* root) {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    };
    const std::unique_ptr<const char, decltype(cleanup)> directory(path, cleanup);

    capsule::Vfs vfs;
    ASSERT_TRUE(vfs.mount_drive(
        'C', std::make_unique<capsule::HostFileSystem>(path)).is_ok());
    HandleTable handles;
    FileManager files(vfs, handles, memory);
    SyncManager sync(handles);
    const Handle handle = files.create_file(
        "C:\\", GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | hid_sdk::kFILE_FLAG_OVERLAPPED);
    ASSERT_NE(handle, INVALID_HANDLE);
    const Handle event = sync.create_event(true, false, "");
    ASSERT_NE(event, NULL_HANDLE);

    constexpr GuestAddr overlapped = BUF + 0x2000;
    constexpr GuestAddr stack = BUF + 0x3000;
    ASSERT_TRUE(memory.write_u32(overlapped + 4, 0xffffffffu).is_ok());
    ASSERT_TRUE(memory.write_u32(overlapped + 16, event).is_ok());
    const std::array<u32, 8> args = {
        handle, static_cast<u32>(BUF), 4096, 0, kAllFilters, 0,
        static_cast<u32>(overlapped), 0,
    };
    for (usize i = 0; i < args.size(); ++i) {
        ASSERT_TRUE(memory.write_u32(stack + 4 + 4 * i, args[i]).is_ok());
    }
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.gpr.rsp = stack;
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);

    {
        Kernel32ExtManager manager(memory, vfs);
        manager.set_handle_table(&handles);
        manager.set_file_manager(&files);
        manager.set_sync_manager(&sync);
        manager.impl_ReadDirectoryChangesW(marshaler);
        ASSERT_EQ(cpu.gpr.rax, 1u);
        EXPECT_EQ(memory.read_u32(overlapped).value_or(0), 0x103u);
        EXPECT_EQ(sync.wait_for_single_object(event, 0), WAIT_TIMEOUT);
    }

    // Same completion as the Windows oracle's "close while pending".
    EXPECT_EQ(memory.read_u32(overlapped).value_or(0), STATUS_NOTIFY_CLEANUP);
    EXPECT_EQ(memory.read_u32(overlapped + 4).value_or(1), 0u);
    EXPECT_EQ(sync.wait_for_single_object(event, 0), WAIT_OBJECT_0);
}
