// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/common.hpp>

#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace vitreo::ipc {

class SharedMemory;

/// Process identity retained in a cross-process job object. Client ID is
/// guest-visible. The start time prevents a reused host PID acquiring a
/// dead process's membership or keeping its handle references alive.
struct JobProcess {
    u64 start_time{};
    u32 host_pid{};
    u32 client_id{};
    bool operator==(const JobProcess&) const = default;
};

struct JobSettings {
    std::array<u8, 144> extended_limits{};
    u32 ui_restrictions{};
};

struct JobUsage {
    u64 user_time{};   ///< 100-nanosecond ticks
    u64 kernel_time{};
    u64 page_faults{};
};

struct JobAccounting {
    JobUsage total;
    JobUsage period;
    u32 total_processes{};
    u32 active_processes{};
    u32 terminated_by_limit{};
};

struct JobMemberSnapshot {
    JobProcess process;
    u32 exit_code{};
    bool exited{};
    bool terminate_requested{};
    JobUsage usage;
    bool in_accounting_period{true};
};

enum class SharedJobStatus { Success, NotFound, Denied, Full, BackendFailure };

/// An owner-independent job control block. It contains no addresses into a
/// process, and its handle counts are distinct from surviving members.
class SharedJob {
public:
    using Authorization = std::function<bool(std::span<const u8>, std::vector<u8>*)>;

    ~SharedJob();
    SharedJob(const SharedJob&) = delete;
    SharedJob& operator=(const SharedJob&) = delete;

    /// Acquire one handle reference on success. Authorization receives the
    /// stored security bytes for an existing object, or a writable security
    /// buffer for a new object.
    [[nodiscard]] static std::shared_ptr<SharedJob> acquire(
        const std::string& name, bool allow_create,
        const Authorization& authorize, SharedJobStatus& status, bool& created);
    [[nodiscard]] static std::shared_ptr<SharedJob> create_anonymous();
    [[nodiscard]] static std::shared_ptr<SharedJob> attach(u64 identity);
    [[nodiscard]] static std::shared_ptr<SharedJob> observe(u64 identity,
                                                            const JobProcess& process);

    [[nodiscard]] const std::string& name() const noexcept { return m_name; }
    [[nodiscard]] u64 identity() const noexcept { return m_identity; }
    [[nodiscard]] bool add_handle();
    /// Release one handle or sweep dead handle owners. On the transition to
    /// zero handles for a kill-on-close job, the caller receives the live
    /// members to terminate. The name cannot be reopened in that interval.
    [[nodiscard]] std::vector<JobProcess> release_handle(bool sweep_only);
    [[nodiscard]] std::vector<JobProcess> request_termination(u32 exit_code);
    [[nodiscard]] std::optional<u32> pending_termination(const JobProcess& process) const;
    [[nodiscard]] bool read_settings(JobSettings& settings) const;
    [[nodiscard]] bool read_accounting(JobAccounting& accounting) const;
    [[nodiscard]] bool write_settings(const JobSettings& settings,
                                      bool extended_limits);
    [[nodiscard]] SharedJobStatus add_member(const JobProcess& process,
                                             bool& inserted);
    void remove_member(const JobProcess& process);
    [[nodiscard]] bool mark_exited(const JobProcess& process, u32 exit_code);
    void record_usage(const JobProcess& process, const JobUsage& usage);
    [[nodiscard]] std::vector<JobMemberSnapshot> members() const;

    /// Processes that hold a handle to the job.
    [[nodiscard]] std::vector<JobProcess> holders() const;
    /// @p process has ended: its handles are closed, whether or not it got to
    /// close them.
    void holder_ended(const JobProcess& process);

    /// Counts what a member has to react to: a termination request and a new
    /// holder. Read it before looking at the job, then wait for it to differ.
    [[nodiscard]] u32 changes() const noexcept;
    /// Blocks while changes() is @p seen, for @p longest at most.
    void wait_for_change(u32 seen, std::chrono::nanoseconds longest) const noexcept;
    /// Ends every wait_for_change on this job, in every process.
    void announce_change() const noexcept;

private:
    SharedJob() = default;
    struct Control;
    [[nodiscard]] static std::shared_ptr<SharedJob> map(u64 identity, bool create);
    [[nodiscard]] bool visit(const std::function<void(Control&)>& operation) const;

    std::string m_name;
    std::shared_ptr<SharedMemory> m_locator;
    std::shared_ptr<SharedMemory> m_memory;
    Control* m_control{};
    u64 m_identity{};
};

/// Tells a job when a process that holds a handle to it ends. A process that is
/// killed closes none of its handles, and only the kernel notices.
class JobHolderWatch {
public:
    explicit JobHolderWatch(std::shared_ptr<SharedJob> job);
    ~JobHolderWatch();
    JobHolderWatch(const JobHolderWatch&) = delete;
    JobHolderWatch& operator=(const JobHolderWatch&) = delete;

    /// Watches @p holders from now on, and no others.
    void follow(const std::vector<JobProcess>& holders);

private:
    struct State;
    std::unique_ptr<State> m_state;
};

[[nodiscard]] JobProcess current_job_process();
[[nodiscard]] bool job_process_alive(const JobProcess& process);
[[nodiscard]] JobUsage sample_job_usage(const JobProcess& process);
void merge_job_usage(JobUsage& existing, const JobUsage& sample);
void add_job_usage(JobUsage& sum, const JobUsage& usage);
[[nodiscard]] bool resets_job_accounting_period(std::span<const u8> extended_limits);

} // namespace vitreo::ipc
