// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_shared_job.cpp
/// @brief What a member of a job in another process learns, and when.

#include "ipc/shared_job.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstring>
#include <optional>
#include <thread>

#include <sys/wait.h>
#include <unistd.h>

namespace vitreo::ipc {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

/// Far longer than an announcement takes; a member that is not told fails here.
constexpr auto kPatience = 10s;

/// A child process that holds one handle to the job until it is killed.
class Holder {
public:
    explicit Holder(u64 identity) {
        int ready[2];
        if (::pipe(ready) != 0) return;
        m_pid = ::fork();
        if (m_pid == 0) {
            const auto job = SharedJob::attach(identity);
            const char held = job != nullptr ? 1 : 0;
            (void)::write(ready[1], &held, 1);
            for (;;) ::pause();
        }
        char held = 0;
        m_holds = m_pid > 0 && ::read(ready[0], &held, 1) == 1 && held == 1;
        ::close(ready[0]);
        ::close(ready[1]);
    }
    ~Holder() { kill(); }
    Holder(const Holder&) = delete;
    Holder& operator=(const Holder&) = delete;

    [[nodiscard]] bool holds() const { return m_holds; }
    /// Ends it as TerminateProcess does: nothing in it runs any more.
    void kill() {
        if (m_pid <= 0) return;
        ::kill(m_pid, SIGKILL);
        ::waitpid(m_pid, nullptr, 0);
        m_pid = -1;
    }

private:
    pid_t m_pid = -1;
    bool m_holds = false;
};

/// A job this process is a member of and holds one handle to.
std::shared_ptr<SharedJob> joined_job(bool kill_on_close) {
    auto job = SharedJob::create_anonymous();
    if (job == nullptr) return nullptr;
    JobSettings settings;
    const u32 flags = kill_on_close ? 0x2000u : 0u;  // KILL_ON_JOB_CLOSE
    std::memcpy(settings.extended_limits.data() + 16, &flags, sizeof(flags));
    bool inserted = false;
    if (!job->write_settings(settings, true) ||
        job->add_member(current_job_process(), inserted) != SharedJobStatus::Success) {
        return nullptr;
    }
    return job;
}

/// Waits for a change after @p seen, over early returns.
bool changed_after(const SharedJob& job, u32 seen) {
    const auto give_up = Clock::now() + kPatience;
    while (job.changes() == seen && Clock::now() < give_up) job.wait_for_change(seen, 1s);
    return job.changes() != seen;
}

TEST(SharedJobTest, ATerminationRequestWakesAMemberThatWaits) {
    const auto job = joined_job(false);
    ASSERT_NE(job, nullptr);
    // A mapping of its own, as every other process has.
    const auto member = SharedJob::observe(job->identity(), current_job_process());
    ASSERT_NE(member, nullptr);
    const u32 seen = member->changes();
    EXPECT_FALSE(member->pending_termination(current_job_process()).has_value());

    std::optional<u32> code;
    Clock::time_point told{};
    std::thread waiter([&] {
        if (!changed_after(*member, seen)) return;
        told = Clock::now();
        code = member->pending_termination(current_job_process());
    });
    std::this_thread::sleep_for(50ms);
    const auto asked = Clock::now();
    EXPECT_EQ(job->request_termination(55).size(), 1u);
    waiter.join();
    EXPECT_EQ(code, std::optional<u32>(55));
    EXPECT_LT(told - asked, 1s);
}

TEST(SharedJobTest, AWaitEndsAtOnceWhenTheChangeCameFirstAndInTimeWithoutOne) {
    const auto job = joined_job(false);
    ASSERT_NE(job, nullptr);
    const u32 seen = job->changes();
    job->announce_change();
    auto start = Clock::now();
    job->wait_for_change(seen, kPatience);
    EXPECT_LT(Clock::now() - start, 1s);
    start = Clock::now();
    job->wait_for_change(job->changes(), 20ms);
    EXPECT_LT(Clock::now() - start, 1s);
    job->wait_for_change(job->changes(), 0ns);
}

// Learn, JOBOBJECT_BASIC_LIMIT_INFORMATION: KILL_ON_JOB_CLOSE ends the members
// "when the last handle to the job is closed", and Windows closes the handles
// of a process that ends, however it ends.
TEST(SharedJobTest, AKilledHolderClosesItsHandle) {
    const auto job = joined_job(true);
    ASSERT_NE(job, nullptr);
    u32 seen = job->changes();
    Holder holder(job->identity());
    ASSERT_TRUE(holder.holds());
    EXPECT_NE(job->changes(), seen) << "members must learn whom to watch";
    ASSERT_EQ(job->holders().size(), 2u);

    JobHolderWatch watch(job);
    watch.follow(job->holders());
    EXPECT_TRUE(job->release_handle(false).empty()) << "the other holder keeps the job";
    ASSERT_EQ(job->holders().size(), 1u);
    seen = job->changes();
    const auto killed = Clock::now();
    holder.kill();
    ASSERT_TRUE(changed_after(*job, seen));
    EXPECT_LT(Clock::now() - killed, 1s);
    EXPECT_TRUE(job->holders().empty());
    const auto ends = job->release_handle(true);
    ASSERT_EQ(ends.size(), 1u);
    EXPECT_EQ(ends[0], current_job_process());
    EXPECT_EQ(job->pending_termination(current_job_process()), std::optional<u32>(0));
}

TEST(SharedJobTest, AHolderThatEndedBeforeItWasWatchedIsNoticed) {
    const auto job = joined_job(true);
    ASSERT_NE(job, nullptr);
    std::vector<JobProcess> holders;
    {
        Holder holder(job->identity());
        ASSERT_TRUE(holder.holds());
        holders = job->holders();
    }
    ASSERT_EQ(holders.size(), 2u);
    JobHolderWatch watch(job);
    const u32 seen = job->changes();
    watch.follow(holders);
    ASSERT_TRUE(changed_after(*job, seen));
    const auto left = job->holders();
    ASSERT_EQ(left.size(), 1u);
    EXPECT_EQ(left[0], current_job_process());
}

} // namespace
} // namespace vitreo::ipc
