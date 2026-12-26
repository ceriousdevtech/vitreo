// SPDX-License-Identifier: LGPL-2.1-only

#include "ipc/shared_job.hpp"

#include "ipc/ipc_gate.hpp"
#include "ipc/process_registry.hpp"
#include "ipc/shared_memory.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include <libproc.h>
#include <sys/proc.h>
#include <sys/resource.h>
#include <unistd.h>

namespace vitreo::ipc {
namespace {

constexpr u32 kControlVersion = 4;
constexpr u32 kLocatorVersion = 3; // A stable u64 generation ID, independent of Control.
constexpr u32 kKillOnClose = 0x00002000; // winnt.h JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
constexpr u32 kJobTime = 0x00000004;    // JOB_OBJECT_LIMIT_JOB_TIME
constexpr usize kLimitFlagsOffset = 16;

struct JobHolder {
    JobProcess process;
    u32 handles{};
};

std::string internal_name(std::string_view kind, const std::string& name) {
    // The leading NUL keeps this key out of the guest section namespace, and
    // prevents the transport's Windows prefix helper stripping Global\.
    std::string key(1, '\0');
    key.append(kind);
    key.append(name);
    return key;
}

} // namespace

struct SharedJob::Control {
    u64 identity{};
    JobSettings settings;
    u32 security_size{};
    u32 name_size{};
    u32 member_count{};
    bool closing{};
    std::array<JobHolder, 256> holders{};
    std::array<JobMemberSnapshot, 4096> members{};
    // A Windows ACL has a USHORT byte length. Reserve room for the rest of
    // the self-contained security description without truncating the ACL.
    std::array<u8, 65536 + 128> security{};
    std::array<char, 4 * 32767> name{};

    void prune() {
        for (auto& holder : holders) {
            if (holder.handles != 0 && !job_process_alive(holder.process)) holder = {};
        }
        for (auto& member : std::span(members).first(member_count)) {
            if (!member.exited && !job_process_alive(member.process)) {
                merge_job_usage(member.usage, sample_job_usage(member.process));
                member.exited = true;
            }
        }
    }

    [[nodiscard]] JobAccounting accounting() {
        prune();
        JobAccounting result;
        result.total_processes = member_count;
        for (auto& member : std::span(members).first(member_count)) {
            if (!member.exited) {
                ++result.active_processes;
                merge_job_usage(member.usage, sample_job_usage(member.process));
            }
            add_job_usage(result.total, member.usage);
            if (member.in_accounting_period) add_job_usage(result.period, member.usage);
        }
        return result;
    }

    [[nodiscard]] bool has_handles() const {
        return std::any_of(holders.begin(), holders.end(),
                           [](const auto& holder) { return holder.handles != 0; });
    }

    [[nodiscard]] bool kill_on_close() const {
        u32 flags = 0;
        std::memcpy(&flags, settings.extended_limits.data() + kLimitFlagsOffset, sizeof(flags));
        return (flags & kKillOnClose) != 0;
    }

    [[nodiscard]] bool add_handle(JobProcess process) {
        if (process.start_time == 0) return false;
        for (auto& holder : holders) {
            if (holder.handles != 0 && holder.process == process) {
                if (holder.handles == UINT32_MAX) return false;
                ++holder.handles;
                return true;
            }
        }
        for (auto& holder : holders) {
            if (holder.handles == 0) {
                holder = {process, 1};
                return true;
            }
        }
        return false;
    }

    void request_termination(u32 exit_code, std::vector<JobProcess>& targets) {
        for (auto& member : std::span(members).first(member_count)) {
            if (member.exited || member.terminate_requested) continue;
            targets.push_back(member.process);
            member.exit_code = exit_code;
            member.terminate_requested = true;
        }
    }
};

JobProcess current_job_process() {
    const auto pid = static_cast<u32>(::getpid());
    return {host_process_start_filetime(pid).value_or(0), pid, windows_process_id_for_host(pid)};
}

bool job_process_alive(const JobProcess& process) {
    if (process.host_pid == 0 || process.start_time == 0) return false;
    struct proc_bsdinfo info{};
    const auto pid = static_cast<pid_t>(process.host_pid);
    return ::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) == sizeof(info) &&
           info.pbi_status != SZOMB &&
           host_process_start_filetime(process.host_pid) == process.start_time;
}

JobUsage sample_job_usage(const JobProcess& process) {
    if (!process.start_time || host_process_start_filetime(process.host_pid) != process.start_time) {
        return {};
    }
    const auto pid = static_cast<pid_t>(process.host_pid);
    proc_taskinfo task{};
    rusage_info_v2 usage{};
    const bool have_task = ::proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &task, sizeof(task)) == sizeof(task);
    const bool have_usage = ::proc_pid_rusage(pid, RUSAGE_INFO_V2,
        reinterpret_cast<rusage_info_t*>(&usage)) == 0;
    if (host_process_start_filetime(process.host_pid) != process.start_time) return {};
    return {have_usage ? usage.ri_user_time / 100 : 0,
            have_usage ? usage.ri_system_time / 100 : 0,
            have_task ? static_cast<u32>(task.pti_faults) : 0};
}

void merge_job_usage(JobUsage& existing, const JobUsage& sample) {
    existing.user_time = std::max(existing.user_time, sample.user_time);
    existing.kernel_time = std::max(existing.kernel_time, sample.kernel_time);
    existing.page_faults = std::max(existing.page_faults, sample.page_faults);
}

void add_job_usage(JobUsage& sum, const JobUsage& usage) {
    sum.user_time += usage.user_time;
    sum.kernel_time += usage.kernel_time;
    sum.page_faults += usage.page_faults;
}

bool resets_job_accounting_period(std::span<const u8> extended_limits) {
    if (extended_limits.size() < kLimitFlagsOffset + sizeof(u32)) return false;
    u32 flags;
    std::memcpy(&flags, extended_limits.data() + kLimitFlagsOffset, sizeof(flags));
    return (flags & kJobTime) != 0;
}

SharedJob::~SharedJob() {
    if (m_control != nullptr) SharedMemory::unmap_view(m_control, sizeof(Control));
}

std::shared_ptr<SharedJob> SharedJob::map(u64 identity, bool create) {
    if (identity == 0) return {};
    const auto key = internal_name("JobControl:", std::to_string(identity));
    auto memory = SharedMemory::create_control(key, sizeof(Control), create, kControlVersion);
    if (!memory || memory->control_tag() != kControlVersion ||
        memory->size() != sizeof(Control) || (create && !memory->is_creator())) {
        return {};
    }
    auto job = std::shared_ptr<SharedJob>(new SharedJob);
    job->m_identity = identity;
    job->m_memory = std::move(memory);
    job->m_control = static_cast<Control*>(job->m_memory->map_view(0, sizeof(Control)));
    return job->m_control != nullptr ? job : nullptr;
}

std::shared_ptr<SharedJob> SharedJob::attach(u64 identity) {
    auto job = map(identity, false);
    if (!job || !job->visit([&](Control& control) {
            job->m_name.assign(control.name.data(), control.name_size);
        })) return {};
    if (!job->m_name.empty()) {
        job->m_locator = SharedMemory::create_control(internal_name("JobName:", job->m_name),
                                                       sizeof(u64), false, kLocatorVersion);
        if (!job->m_locator) return {};
    }
    return job->add_handle() ? job : nullptr;
}

std::shared_ptr<SharedJob> SharedJob::create_anonymous() {
    u64 identity = 0;
    do { ::arc4random_buf(&identity, sizeof(identity)); } while (identity == 0);
    auto job = map(identity, true);
    if (!job || !job->m_control->add_handle(current_job_process())) return {};
    job->m_control->identity = identity;
    return job;
}

std::shared_ptr<SharedJob> SharedJob::observe(u64 identity, const JobProcess& process) {
    auto job = map(identity, false);
    if (!job) return {};
    bool member = false;
    if (!job->visit([&](Control& control) {
            const auto members = std::span(control.members).first(control.member_count);
            member = std::any_of(members.begin(), members.end(), [&](const auto& entry) {
                return entry.process == process && !entry.exited;
            });
        })) return {};
    return member ? job : nullptr;
}

std::shared_ptr<SharedJob> SharedJob::acquire(
    const std::string& name, bool allow_create,
    const Authorization& authorize, SharedJobStatus& status, bool& created) {
    status = SharedJobStatus::BackendFailure;
    created = false;
    auto locator = SharedMemory::create_control(internal_name("JobName:", name),
                                                sizeof(u64), allow_create, kLocatorVersion);
    if (!locator || locator->control_tag() != kLocatorVersion || locator->size() != sizeof(u64)) {
        if (!locator && !allow_create) status = SharedJobStatus::NotFound;
        return {};
    }
    auto* location = static_cast<u64*>(locator->map_view(0, sizeof(u64)));
    if (location == nullptr) return {};
    const auto unmap = [](u64* address) { SharedMemory::unmap_view(address, sizeof(u64)); };
    std::unique_ptr<u64, decltype(unmap)> mapping(location, unmap);

    const auto caller = current_job_process();
    for (;;) {
        u64 observed = 0;
        if (!SharedMemory::with_control_lock([&] { observed = *location; })) return {};
        auto old_job = map(observed, false);
        bool retry = false;
        if (!SharedMemory::with_control_lock([&] {
                if (*location != observed) {
                    retry = true;
                    return;
                }
                status = SharedJobStatus::NotFound;
                if (!old_job) return;
                auto& control = *old_job->m_control;
                control.prune();
                if (control.identity != observed || !control.has_handles() || control.closing) {
                    return;
                }
                const auto descriptor = std::span<const u8>(control.security)
                    .first(control.security_size);
                if (authorize && !authorize(descriptor, nullptr)) {
                    status = SharedJobStatus::Denied;
                } else {
                    status = control.add_handle(caller) ? SharedJobStatus::Success
                                                         : SharedJobStatus::Full;
                }
            })) return {};
        if (retry) continue;
        if (status == SharedJobStatus::Success) {
            old_job->m_name = name;
            old_job->m_locator = locator;
            return old_job;
        }
        if (status != SharedJobStatus::NotFound || !allow_create) return {};

        u64 identity = 0;
        do { ::arc4random_buf(&identity, sizeof(identity)); } while (identity == 0);
        auto new_job = map(identity, true);
        if (!new_job) {
            status = SharedJobStatus::BackendFailure;
            return {};
        }
        auto& control = *new_job->m_control;
        std::vector<u8> security;
        if (authorize && !authorize({}, &security)) {
            status = SharedJobStatus::Denied;
            return {};
        }
        if (security.size() > control.security.size() || name.size() > control.name.size()) {
            status = SharedJobStatus::Full;
            return {};
        }
        control.identity = identity;
        std::copy(security.begin(), security.end(), control.security.begin());
        control.security_size = static_cast<u32>(security.size());
        std::copy(name.begin(), name.end(), control.name.begin());
        control.name_size = static_cast<u32>(name.size());
        if (!control.add_handle(caller)) {
            status = SharedJobStatus::Full;
            return {};
        }
        if (!SharedMemory::with_control_lock([&] {
                if (*location != observed) {
                    retry = true;
                    return;
                }
                *location = identity;
            })) {
            status = SharedJobStatus::BackendFailure;
            return {};
        }
        if (retry) continue;
        new_job->m_name = name;
        new_job->m_locator = locator;
        created = true;
        status = SharedJobStatus::Success;
        return new_job;
    }
}

bool SharedJob::visit(const std::function<void(Control&)>& operation) const {
    bool found = false;
    return SharedMemory::with_control_lock([&] {
        if (m_control->identity != m_identity) return;
        operation(*m_control);
        found = true;
    }) && found;
}

bool SharedJob::add_handle() {
    const auto caller = current_job_process();
    bool added = false;
    return visit([&](Control& c) {
        c.prune();
        added = !c.closing && c.has_handles() && c.add_handle(caller);
    }) && added;
}

std::vector<JobProcess> SharedJob::release_handle(bool sweep_only) {
    const auto caller = current_job_process();
    std::vector<JobProcess> kill;
    (void)visit([&](Control& c) {
        c.prune();
        if (!sweep_only) {
            for (auto& holder : c.holders) {
                if (holder.handles != 0 && holder.process == caller) {
                    if (--holder.handles == 0) holder = {};
                    break;
                }
            }
        }
        if (c.closing || c.has_handles() || !c.kill_on_close()) return;
        c.request_termination(0, kill);
        c.closing = true;
    });
    return kill;
}

std::vector<JobProcess> SharedJob::request_termination(u32 exit_code) {
    std::vector<JobProcess> targets;
    (void)visit([&](Control& control) {
        control.prune();
        control.request_termination(exit_code, targets);
    });
    return targets;
}

std::optional<u32> SharedJob::pending_termination(const JobProcess& process) const {
    std::optional<u32> code;
    (void)visit([&](Control& control) {
        for (const auto& member : std::span(control.members).first(control.member_count)) {
            if (member.process == process && member.terminate_requested && !member.exited) {
                code = member.exit_code;
                break;
            }
        }
    });
    return code;
}

bool SharedJob::read_settings(JobSettings& settings) const {
    return visit([&](Control& c) { settings = c.settings; });
}

bool SharedJob::read_accounting(JobAccounting& accounting) const {
    return visit([&](Control& c) { accounting = c.accounting(); });
}

bool SharedJob::write_settings(const JobSettings& settings, bool extended_limits) {
    return visit([&](Control& c) {
        if (extended_limits) {
            if (resets_job_accounting_period(settings.extended_limits)) {
                c.prune();
                for (auto& member : std::span(c.members).first(c.member_count)) {
                    if (member.exited) member.in_accounting_period = false;
                }
            }
            c.settings.extended_limits = settings.extended_limits;
        } else {
            c.settings.ui_restrictions = settings.ui_restrictions;
        }
    });
}

SharedJobStatus SharedJob::add_member(const JobProcess& process, bool& inserted) {
    inserted = false;
    auto status = SharedJobStatus::NotFound;
    (void)visit([&](Control& c) {
        if (c.closing || !job_process_alive(process)) return;
        const auto members = std::span(c.members).first(c.member_count);
        if (std::any_of(members.begin(), members.end(), [&](const auto& member) {
                return member.process == process;
            })) {
            status = SharedJobStatus::Success;
            return;
        }
        if (c.member_count >= c.members.size()) {
            status = SharedJobStatus::Full;
            return;
        }
        auto& member = c.members[c.member_count++];
        member = {};
        member.process = process;
        member.usage = sample_job_usage(process);
        inserted = true;
        status = SharedJobStatus::Success;
    });
    return status;
}

void SharedJob::remove_member(const JobProcess& process) {
    (void)visit([&](Control& control) {
        auto members = std::span(control.members).first(control.member_count);
        const auto end = std::remove_if(members.begin(), members.end(), [&](const auto& member) {
            return member.process == process;
        });
        control.member_count = static_cast<u32>(end - members.begin());
    });
}

bool SharedJob::mark_exited(const JobProcess& process, u32 exit_code) {
    bool changed = false;
    return visit([&](Control& c) {
        for (auto& member : std::span(c.members).first(c.member_count)) {
            if (member.process == process) {
                merge_job_usage(member.usage, sample_job_usage(process));
                changed = !member.exited;
                member.exited = true;
                member.exit_code = exit_code;
                break;
            }
        }
    }) && changed;
}

void SharedJob::record_usage(const JobProcess& process, const JobUsage& usage) {
    (void)visit([&](Control& c) {
        for (auto& member : std::span(c.members).first(c.member_count)) {
            if (member.process == process) {
                merge_job_usage(member.usage, usage);
                break;
            }
        }
    });
}

std::vector<JobMemberSnapshot> SharedJob::members() const {
    std::vector<JobMemberSnapshot> members;
    (void)visit([&](Control& c) {
        c.prune();
        members.assign(c.members.begin(), c.members.begin() + c.member_count);
    });
    return members;
}

} // namespace vitreo::ipc
