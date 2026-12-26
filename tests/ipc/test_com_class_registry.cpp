// SPDX-License-Identifier: LGPL-2.1-only

#include "ipc/com_class_registry.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <thread>

#include <sys/wait.h>
#include <unistd.h>

namespace vitreo::ipc {
namespace {

constexpr ComClassId kWaitClsid{
    0x21, 0x43, 0x65, 0x87, 0x09, 0xba, 0xdc, 0xfe,
    0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
constexpr u32 kLocalServer = 0x4;
// Generous: only reached when a wake is lost.
constexpr auto kWatchdog = std::chrono::seconds(30);
constexpr auto kUnreachedTimeout = std::chrono::minutes(2);

template <typename Done>
bool wait_until(Done done) {
    const auto deadline = std::chrono::steady_clock::now() + kWatchdog;
    while (!done()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::yield();
    }
    return true;
}

/// A child host process that blocks until its pipe is closed, then exits.
class ServerChild {
public:
    ServerChild() {
        int fds[2];
        if (::pipe(fds) != 0) return;
        m_pid = ::fork();
        if (m_pid == 0) {
            ::close(fds[1]);
            char byte;
            while (::read(fds[0], &byte, 1) != 0) {}
            ::_exit(0);
        }
        ::close(fds[0]);
        if (m_pid > 0) {
            m_release_fd = fds[1];
        } else {
            ::close(fds[1]);
        }
    }
    ~ServerChild() {
        exit_now();
        if (m_pid > 0) {
            int status = 0;
            (void)::waitpid(m_pid, &status, 0);
        }
    }
    ServerChild(const ServerChild&) = delete;
    ServerChild& operator=(const ServerChild&) = delete;

    [[nodiscard]] pid_t pid() const noexcept { return m_pid; }
    void exit_now() {
        if (m_release_fd >= 0) ::close(m_release_fd);
        m_release_fd = -1;
    }

private:
    pid_t m_pid{-1};
    int m_release_fd{-1};
};

class ComClassRegistryTest : public ::testing::Test {
protected:
    void SetUp() override {
        m_root = std::filesystem::temp_directory_path() /
            ("vitreo-com-class-" + std::to_string(::getpid()));
        std::error_code ec;
        std::filesystem::remove_all(m_root, ec);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(m_root, ec);
    }

    /// Wait for @p waiter; past the watchdog, publish the class so a waiter
    /// that missed its wake returns instead of hanging the test.
    ComClassWaitResult finish_wait(std::future<ComClassWaitResult>& waiter) {
        if (waiter.wait_for(kWatchdog) != std::future_status::ready) {
            ADD_FAILURE() << "wait_for_com_class missed its wake";
            ComClassRegistration rescue(
                m_root.string(), kWaitClsid, 99, 0x1000, kLocalServer, 1, 8,
                false);
            return waiter.get();
        }
        return waiter.get();
    }

    std::filesystem::path m_root;
};

TEST_F(ComClassRegistryTest, PublishesSuspendsResumesAndRevokesClassObject) {
    const ComClassId clsid{
        0x12, 0x34, 0x56, 0x78, 0x90, 0xab, 0xcd, 0xef,
        0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80};
    constexpr u64 kClassObject = 0x1234567887654321ull;
    ComClassSnapshot found{};

    {
        ComClassRegistration registration(
            m_root.string(), clsid, 7, kClassObject, kLocalServer, 1, 4,
            true);
        ASSERT_TRUE(registration.valid());
        EXPECT_FALSE(find_com_class(
            m_root.string(), clsid, kLocalServer, found));

        ASSERT_TRUE(registration.set_suspended(false));
        ASSERT_TRUE(find_com_class(
            m_root.string(), clsid, kLocalServer, found));
        EXPECT_EQ(found.owner_pid, static_cast<u32>(::getpid()));
        EXPECT_EQ(found.cookie, 7u);
        EXPECT_EQ(found.class_object, kClassObject);
        EXPECT_EQ(found.pointer_size, 4u);
        EXPECT_FALSE(find_com_class(m_root.string(), clsid, 0x1, found));

        ASSERT_TRUE(registration.set_suspended(true));
        EXPECT_FALSE(find_com_class(
            m_root.string(), clsid, kLocalServer, found));
    }

    EXPECT_FALSE(find_com_class(
        m_root.string(), clsid, kLocalServer, found));
}

// CoRegisterClassObject in the started server completes a pending
// activation: the waiter wakes on the publication, including when neither
// the capsule's class table nor the class directory exists yet.
TEST_F(ComClassRegistryTest, WaitWakesWhenClassIsPublishedAfterWaitStarts) {
    ServerChild server;
    ASSERT_GT(server.pid(), 0);
    ASSERT_FALSE(std::filesystem::exists(m_root));
    ComClassSnapshot found{};
    auto waiter = std::async(std::launch::async, [&] {
        return wait_for_com_class(m_root.string(), kWaitClsid, kLocalServer,
                                  server.pid(), kUnreachedTimeout, found);
    });
    // Lets the waiter arm its watch first; the result does not depend on it.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ComClassRegistration registration(
        m_root.string(), kWaitClsid, 11, 0x5000, kLocalServer, 1, 8, false);
    EXPECT_TRUE(registration.valid());

    EXPECT_EQ(finish_wait(waiter), ComClassWaitResult::Found);
    EXPECT_EQ(found.owner_pid, static_cast<u32>(::getpid()));
    EXPECT_EQ(found.cookie, 11u);
    EXPECT_EQ(found.class_object, 0x5000u);
}

// A suspended publication (REGCLS_SUSPENDED) is not available until
// CoResumeClassObjects rewrites it; the rewrite is a rename in the class
// directory and must wake the waiter.
TEST_F(ComClassRegistryTest, WaitWakesWhenSuspendedClassIsResumed) {
    ServerChild server;
    ASSERT_GT(server.pid(), 0);
    ComClassRegistration registration(
        m_root.string(), kWaitClsid, 12, 0x6000, kLocalServer, 1, 4, true);
    ASSERT_TRUE(registration.valid());
    ComClassSnapshot found{};
    auto waiter = std::async(std::launch::async, [&] {
        return wait_for_com_class(m_root.string(), kWaitClsid, kLocalServer,
                                  server.pid(), kUnreachedTimeout, found);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_TRUE(registration.set_suspended(false));

    EXPECT_EQ(finish_wait(waiter), ComClassWaitResult::Found);
    EXPECT_EQ(found.cookie, 12u);
}

// CoCreateInstance: a started server that exits without registering its
// class is CO_E_SERVER_EXEC_FAILURE; the waiter learns of the exit at once.
TEST_F(ComClassRegistryTest, WaitEndsWhenServerExitsBeforePublishing) {
    ServerChild server;
    ASSERT_GT(server.pid(), 0);
    ComClassSnapshot found{};
    auto waiter = std::async(std::launch::async, [&] {
        return wait_for_com_class(m_root.string(), kWaitClsid, kLocalServer,
                                  server.pid(), kUnreachedTimeout, found);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    server.exit_now();

    EXPECT_EQ(finish_wait(waiter), ComClassWaitResult::ServerExited);
}

TEST_F(ComClassRegistryTest, WaitEndsForServerThatAlreadyExited) {
    pid_t exited = -1;
    {
        ServerChild server;
        ASSERT_GT(server.pid(), 0);
        exited = server.pid();
    }
    ComClassSnapshot found{};
    auto waiter = std::async(std::launch::async, [&] {
        return wait_for_com_class(m_root.string(), kWaitClsid, kLocalServer,
                                  exited, kUnreachedTimeout, found);
    });

    EXPECT_EQ(finish_wait(waiter), ComClassWaitResult::ServerExited);
}

TEST_F(ComClassRegistryTest, WaitWithoutServerPidUsesCallerTimeout) {
    ComClassSnapshot found{};
    EXPECT_EQ(wait_for_com_class(m_root.string(), kWaitClsid, kLocalServer, 0,
                                 std::chrono::milliseconds(0), found),
              ComClassWaitResult::TimedOut);
    EXPECT_EQ(wait_for_com_class(m_root.string(), kWaitClsid, kLocalServer, 0,
                                 std::chrono::milliseconds(20), found),
              ComClassWaitResult::TimedOut);

    ComClassRegistration registration(
        m_root.string(), kWaitClsid, 13, 0x7000, kLocalServer, 1, 8, false);
    ASSERT_TRUE(registration.valid());
    EXPECT_EQ(wait_for_com_class(m_root.string(), kWaitClsid, kLocalServer, 0,
                                 std::chrono::milliseconds(0), found),
              ComClassWaitResult::Found);
    EXPECT_EQ(found.cookie, 13u);

    EXPECT_EQ(wait_for_com_class(std::string(), kWaitClsid, kLocalServer, 0,
                                 std::chrono::milliseconds(0), found),
              ComClassWaitResult::Failed);
}

// A started server that stays alive without registering its class still ends
// the activation once the server-start timeout elapses.
TEST_F(ComClassRegistryTest, WaitForRunningServerEndsAtTimeout) {
    ServerChild server;
    ASSERT_GT(server.pid(), 0);
    ComClassSnapshot found{};
    const auto started = std::chrono::steady_clock::now();
    EXPECT_EQ(wait_for_com_class(m_root.string(), kWaitClsid, kLocalServer,
                                 server.pid(), std::chrono::milliseconds(20),
                                 found),
              ComClassWaitResult::TimedOut);
    EXPECT_GE(std::chrono::steady_clock::now() - started,
              std::chrono::milliseconds(20));
}

// wake() makes the waiter re-check its cancel predicate: a wake with the
// predicate still false keeps waiting, one after it turns true ends the wait.
TEST_F(ComClassRegistryTest, WakeRechecksCancelPredicate) {
    ServerChild server;
    ASSERT_GT(server.pid(), 0);
    ComClassWait wait;
    std::atomic<bool> cancel{false};
    std::atomic<int> checks{0};
    ComClassSnapshot found{};
    auto waiter = std::async(std::launch::async, [&] {
        return wait.wait(m_root.string(), kWaitClsid, kLocalServer,
                         server.pid(), kUnreachedTimeout,
                         [&] {
                             ++checks;
                             return cancel.load();
                         },
                         found);
    });
    EXPECT_TRUE(wait_until([&] { return checks.load() >= 1; }));
    wait.wake();
    EXPECT_TRUE(wait_until([&] { return checks.load() >= 2; }));
    EXPECT_NE(waiter.wait_for(std::chrono::milliseconds(20)),
              std::future_status::ready);

    cancel = true;
    wait.wake();
    EXPECT_EQ(finish_wait(waiter), ComClassWaitResult::Cancelled);
}

// A wake posted before the waiter reaches kevent() is not lost.
TEST_F(ComClassRegistryTest, WakeBeforeWaitIsDelivered) {
    ServerChild server;
    ASSERT_GT(server.pid(), 0);
    ComClassWait wait;
    wait.wake();
    std::atomic<int> checks{0};
    ComClassSnapshot found{};
    auto waiter = std::async(std::launch::async, [&] {
        return wait.wait(m_root.string(), kWaitClsid, kLocalServer,
                         server.pid(), kUnreachedTimeout,
                         [&] { return checks++ > 0; }, found);
    });
    EXPECT_EQ(finish_wait(waiter), ComClassWaitResult::Cancelled);
}

TEST_F(ComClassRegistryTest, PublishesAndRevokesRunningObjectByMoniker) {
    constexpr std::string_view kMoniker =
        "!{8B8F45A0-C312-984D-8183-BFF84F2770D2}";
    constexpr u64 kObject = 0x1234567887654321ull;
    RotObjectSnapshot found{};

    {
        RotObjectRegistration registration(
            m_root.string(), kMoniker, 17, kObject, 8);
        ASSERT_TRUE(registration.valid());
        ASSERT_TRUE(find_rot_object(m_root.string(), kMoniker, found));
        EXPECT_EQ(found.owner_pid, static_cast<u32>(::getpid()));
        EXPECT_EQ(found.cookie, 17u);
        EXPECT_EQ(found.object, kObject);
        EXPECT_EQ(found.pointer_size, 8u);
        EXPECT_FALSE(find_rot_object(
            m_root.string(), "!{00000000-0000-0000-0000-000000000000}",
            found));
    }

    EXPECT_FALSE(find_rot_object(m_root.string(), kMoniker, found));
}

} // namespace
} // namespace vitreo::ipc
