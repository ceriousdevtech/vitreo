// SPDX-License-Identifier: LGPL-2.1-only

/// @file job.cpp
/// @brief Job objects: grouping processes so they can be limited and killed together.
///
/// Create/Assign/Query/SetInformation/Terminate plus the completion-port
/// notification a job owner subscribes to. The state lives in
/// Kernel32ExtManager (m_jobs, guarded by m_job_mutex); this file is the Win32
/// face of it.
///
/// The cross-process memory and thread calls are a separate surface, in
/// remote.cpp.

#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/memory/guest_memory.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/process_handle.hpp"
#include "ipc/process_registry.hpp"
#include "ipc/shared_job.hpp"
#include "winapi/system/ntdll/object/named_object_directory.hpp"
#include "winapi/kernel32/synchronization/sync_exports.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "ipc/hwnd_registry.hpp"
#include "core/sync/ntsync.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"

#include <array>
#include <charconv>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

namespace {

constexpr usize kExtendedLimits32Size = 112;
constexpr usize kExtendedLimits64Size = 144;

// winnt.h JOBOBJECT_EXTENDED_LIMIT_INFORMATION. Use its x64 layout as the
// canonical record, so a job opened by both ABIs has one limits value.
std::vector<u8> transcode_extended_limits(std::vector<u8> source,
                                           bool source_is_64,
                                           bool target_is_64) {
    if (source_is_64 == target_is_64) return source;
    std::vector<u8> target(target_is_64 ? kExtendedLimits64Size : kExtendedLimits32Size);
    struct Field { usize offset32; usize offset64; usize size32; };
    constexpr std::array fields = {
        Field{0, 0, 20},        // times and LimitFlags
        Field{20, 24, 4},       // MinimumWorkingSetSize
        Field{24, 32, 4},       // MaximumWorkingSetSize
        Field{28, 40, 4},       // ActiveProcessLimit
        Field{32, 48, 4},       // Affinity
        Field{36, 56, 8},       // PriorityClass and SchedulingClass
        Field{48, 64, 48},      // IoInfo
        Field{96, 112, 4},      // ProcessMemoryLimit
        Field{100, 120, 4},     // JobMemoryLimit
        Field{104, 128, 4},     // PeakProcessMemoryUsed
        Field{108, 136, 4},     // PeakJobMemoryUsed
    };
    for (const auto& field : fields) {
        std::memcpy(target.data() + (target_is_64 ? field.offset64 : field.offset32),
                    source.data() + (source_is_64 ? field.offset64 : field.offset32),
                    field.size32);
    }
    return target;
}

} // namespace

namespace {

constexpr u32 kJobAssignProcess = 0x0001;
constexpr u32 kJobSetAttributes = 0x0002;
constexpr u32 kJobQuery = 0x0004;
constexpr u32 kJobTerminate = 0x0008;
constexpr u32 kJobSecurityAttributes = 0x0010;
constexpr u32 kJobAllAccess = 0x001f003f; // winnt.h, including JOB_OBJECT_IMPERSONATE
constexpr u32 kJobGenericRead = sync_access::READ_CONTROL | kJobQuery;
constexpr u32 kJobGenericWrite = sync_access::READ_CONTROL | kJobAssignProcess |
                                 kJobSetAttributes | kJobSecurityAttributes;
constexpr u32 kJobGenericExecute = sync_access::READ_CONTROL | sync_access::SYNCHRONIZE |
                                   kJobTerminate;

struct JobSecurityHeader {
    u32 owner_size;
    u32 label_rid;
    u32 label_policy;
    u32 flags;
};

enum JobSecurityFlag : u32 { Dacl = 1, Label = 2, Audit = 4, UnsupportedSacl = 8 };

std::vector<u8> encode_job_security(const object_access::Descriptor& descriptor) {
    const JobSecurityHeader header{static_cast<u32>(descriptor.owner.size()),
        descriptor.label_rid, descriptor.label_policy,
        (descriptor.dacl ? Dacl : 0u) | (descriptor.has_label ? Label : 0u) |
        (descriptor.has_audit ? Audit : 0u) | (descriptor.unsupported_sacl ? UnsupportedSacl : 0u)};
    std::vector<u8> out(sizeof(header));
    std::memcpy(out.data(), &header, sizeof(header));
    out.insert(out.end(), descriptor.owner.begin(), descriptor.owner.end());
    if (descriptor.dacl) out.insert(out.end(), descriptor.dacl->begin(), descriptor.dacl->end());
    return out;
}

bool decode_job_security(std::span<const u8> source, object_access::Descriptor& descriptor) {
    JobSecurityHeader header{};
    if (source.size() < sizeof(header)) return false;
    std::memcpy(&header, source.data(), sizeof(header));
    source = source.subspan(sizeof(header));
    if (header.owner_size > source.size()) return false;
    const auto owner = source.first(header.owner_size);
    descriptor.owner.assign(owner.begin(), owner.end());
    source = source.subspan(header.owner_size);
    if (header.flags & Dacl) descriptor.dacl.emplace(source.begin(), source.end());
    descriptor.has_label = (header.flags & Label) != 0;
    descriptor.has_audit = (header.flags & Audit) != 0;
    descriptor.unsupported_sacl = (header.flags & UnsupportedSacl) != 0;
    descriptor.label_rid = header.label_rid;
    descriptor.label_policy = header.label_policy;
    return true;
}

u32 job_access_error(object_access::Result result) {
    if (result == object_access::Result::Unsupported) {
        static std::atomic_flag reported;
        if (!reported.test_and_set()) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!JobObjectSecurity: unsupported SACL or DACL ACE\n");
        }
        return error_codes::ERROR_NOT_SUPPORTED;
    }
    return result == object_access::Result::Invalid ? error_codes::ERROR_INVALID_ACL
                                                     : error_codes::ERROR_ACCESS_DENIED;
}

u32 validate_job_name(std::string_view name, bool create) {
    if (name.empty()) return create ? 0u : error_codes::ERROR_INVALID_HANDLE;
    const bool explicit_namespace = name.starts_with("Global\\") || name.starts_with("Local\\");
    const auto body = explicit_namespace ? name.substr(name.find('\\') + 1) : name;
    if (body.empty()) return error_codes::ERROR_INVALID_NAME;
    if (body.find('\\') != std::string_view::npos) return error_codes::ERROR_PATH_NOT_FOUND;
    return 0;
}

bool job_name_from_ansi(std::string& name) {
    if (name.empty()) return true;
    const auto* bytes = reinterpret_cast<const u8*>(name.data());
    const auto length = codepage::multi_byte_to_wide(codepage::kCpAcp, 0,
        bytes, name.size(), nullptr, 0);
    std::vector<u16> wide(length.count);
    const auto converted = codepage::multi_byte_to_wide(codepage::kCpAcp, 0,
        bytes, name.size(), wide.data(), wide.size());
    if (!length.ok() || !converted.ok()) {
        set_last_error(length.ok() ? converted.error : length.error);
        return false;
    }
    name = utf16_to_utf8(wide.data(), static_cast<int>(wide.size()));
    return true;
}

} // namespace

void Kernel32ExtManager::impl_CreateJobObjectA(Marshaler& m) {
    create_or_open_job(m, true, false);
}

void Kernel32ExtManager::impl_CreateJobObjectW(Marshaler& m) {
    create_or_open_job(m, true, true);
}

void Kernel32ExtManager::impl_OpenJobObjectA(Marshaler& m) {
    create_or_open_job(m, false, false);
}

void Kernel32ExtManager::impl_OpenJobObjectW(Marshaler& m) {
    create_or_open_job(m, false, true);
}

void Kernel32ExtManager::create_or_open_job(Marshaler& m, bool create, bool wide) {
    m.set_return(0);
    if (m_handle_table == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_FUNCTION);
        return;
    }
    const GuestAddr name_ptr = m.arg_ptr(create ? 1 : 2);
    std::string name;
    if (name_ptr != 0) {
        const auto value = wide ? m.read_wide_string(name_ptr) : m.read_ansi_string(name_ptr);
        if (value.is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            return;
        }
        name = value.value();
        if (!wide && !job_name_from_ansi(name)) return;
    } else if (!create) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    const u32 name_error = validate_job_name(name, create);
    if (name_error != 0) {
        set_last_error(name_error);
        return;
    }
    name = normalize_named_object_name(std::move(name));

    const GuestAddr attrs = create ? m.arg_ptr(0) : 0;
    u32 handle_flags = !create && m.arg32(1) != 0 ? HandleFlags::Inherit : 0;
    if (attrs != 0) {
        const auto inherit = m.read_u32(attrs + (m.cpu_is_64bit() ? 16 : 8));
        if (inherit.is_err()) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            return;
        }
        if (inherit.value() != 0) handle_flags = HandleFlags::Inherit;
    }

    const auto token = m_security_stubs != nullptr
        ? m_security_stubs->effective_object_token() : object_access::Token{};
    object_access::Descriptor descriptor;
    const auto capture_security = [&] {
        if (m_sync_manager != nullptr) {
            return m_sync_manager->capture_object_security(
                descriptor, sync_security_attributes_factory(m, attrs));
        }
        descriptor.owner = token.user;
        if (!token.default_dacl.empty()) descriptor.dacl = token.default_dacl;
        return sync_security_attributes_factory(m, attrs)(descriptor);
    };

    auto state = std::make_shared<JobState>();
    bool created = create;
    u32 granted = kJobAllAccess;
    if (name.empty()) {
        if (!capture_security()) return;
        if (m_process_session) {
            state->shared = ipc::SharedJob::create_anonymous();
            if (!state->shared) {
                set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
                return;
            }
        } else {
            state->extended_limits.assign(kExtendedLimits64Size, 0);
        }
    } else {
        std::lock_guard lock(m_job_mutex);
        const auto locally_held = std::any_of(m_jobs.begin(), m_jobs.end(), [&](const auto& entry) {
            const auto& job = entry.second;
            return job->shared && job->shared->name() == name;
        });
        const auto claim = named_object_claim(name, NamedObjectKind::Job, create);
        if (claim != NamedObjectClaim::Acquired) {
            set_last_error(claim == NamedObjectClaim::Absent ? error_codes::ERROR_FILE_NOT_FOUND
                : claim == NamedObjectClaim::OtherKind ? error_codes::ERROR_INVALID_HANDLE
                                                     : error_codes::ERROR_GEN_FAILURE);
            return;
        }
        ipc::SharedJobStatus status{};
        u32 access_error = error_codes::ERROR_ACCESS_DENIED;
        const u32 desired = create ? kJobAllAccess : static_cast<u32>(m.arg(0));
        // Capture a creator descriptor only for a genuinely new object. The
        // existing object's descriptor controls same-name create/open.
        state->shared = ipc::SharedJob::acquire(name, create,
            [&](std::span<const u8> bytes, std::vector<u8>* initial_security) {
                if (initial_security != nullptr) {
                    if (!capture_security()) {
                        access_error = get_last_error();
                        return false;
                    }
                    *initial_security = encode_job_security(descriptor);
                    return true;
                }
                const u32 mapped = object_access::map_generic(
                    desired, kJobAllAccess, kJobGenericRead, kJobGenericWrite, kJobGenericExecute);
                if (desired == 0 ||
                    (mapped & ~(kJobAllAccess | sync_access::MAXIMUM_ALLOWED |
                                sync_access::ACCESS_SYSTEM_SECURITY)) != 0) return false;
                object_access::Descriptor stored;
                if (!decode_job_security(bytes, stored)) {
                    access_error = error_codes::ERROR_INVALID_SECURITY_DESCR;
                    return false;
                }
                const auto access = object_access::evaluate(stored, token, desired, kJobAllAccess,
                    kJobGenericRead, kJobGenericWrite, kJobGenericExecute, granted);
                if (access == object_access::Result::Granted) return true;
                access_error = job_access_error(access);
                return false;
            }, status, created);
        if (!state->shared) {
            if (!locally_held) named_object_unregister(name, NamedObjectKind::Job);
            switch (status) {
                case ipc::SharedJobStatus::NotFound: set_last_error(error_codes::ERROR_FILE_NOT_FOUND); return;
                case ipc::SharedJobStatus::Denied: set_last_error(access_error); return;
                case ipc::SharedJobStatus::Full: set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY); return;
                default: set_last_error(error_codes::ERROR_GEN_FAILURE); return;
            }
        }
        const auto identity = state->shared->identity();
        for (const auto& [handle, other] : m_jobs) {
            (void)handle;
            if (other->shared && other->shared->identity() == identity) {
                state = other;
                break;
            }
        }
        const Handle handle = m_handle_table->allocate(HandleType::Job, nullptr, handle_flags, granted);
        m_jobs[handle] = state;
        if (create) set_last_error(created ? error_codes::ERROR_SUCCESS : error_codes::ERROR_ALREADY_EXISTS);
        m.set_return(handle);
        return;
    }

    const Handle handle = m_handle_table->allocate(HandleType::Job, nullptr, handle_flags, granted);
    {
        std::lock_guard lock(m_job_mutex);
        m_jobs[handle] = std::move(state);
    }
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(handle);
}

std::shared_ptr<Kernel32ExtManager::JobState> Kernel32ExtManager::job_from_handle(
        Handle handle, u32 required, bool allow_current) {
    std::lock_guard lock(m_job_mutex);
    if (allow_current && !handle) {
        if (!m_current_jobs.empty()) return m_current_jobs.back();
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        return {};
    }
    const auto found = m_jobs.find(handle);
    if (found == m_jobs.end()) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return {};
    }
    if ((m_handle_table->get_access(handle) & required) != required) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        return {};
    }
    return found->second;
}

std::optional<std::string> Kernel32ExtManager::prepare_job_transfer_descriptor(
        Handle source, u32 access, bool inherit) {
    const auto job = job_from_handle(source, 0);
    if (!job) return std::nullopt;
    if (!job->shared) {
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        return std::nullopt;
    }
    access = object_access::map_generic(access, kJobAllAccess, kJobGenericRead,
                                        kJobGenericWrite, kJobGenericExecute);
    if ((access & ~m_handle_table->get_access(source)) != 0) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        return std::nullopt;
    }
    return "J," + std::to_string(source) + ',' + std::to_string(access) + ',' +
           std::to_string(inherit ? HandleFlags::Inherit : 0) + ',' +
           std::to_string(job->shared->identity());
}

Handle Kernel32ExtManager::import_job_transfer_descriptor(std::string_view descriptor,
                                                          bool inherited) {
    if (!descriptor.starts_with("J,") || m_handle_table == nullptr) return NULL_HANDLE;
    descriptor.remove_prefix(2);
    std::array<u64, 4> fields{};
    for (usize i = 0; i < fields.size(); ++i) {
        const auto comma = descriptor.find(',');
        const auto field = descriptor.substr(0, comma);
        const auto parsed = std::from_chars(field.data(), field.data() + field.size(), fields[i]);
        if (parsed.ec != std::errc{} || parsed.ptr != field.data() + field.size() ||
            (comma == std::string_view::npos) != (i + 1 == fields.size())) return NULL_HANDLE;
        if (comma != std::string_view::npos) descriptor.remove_prefix(comma + 1);
    }
    const auto [value, access, flags, identity] = fields;
    if (value > UINT32_MAX || access > UINT32_MAX || (flags & ~HandleFlags::Inherit) != 0) {
        return NULL_HANDLE;
    }
    auto shared = ipc::SharedJob::attach(identity);
    if (!shared) return NULL_HANDLE;
    const auto& name = shared->name();
    std::lock_guard lock(m_job_mutex);
    bool already_registered = false;
    std::shared_ptr<JobState> state;
    for (const auto& [handle, job] : m_jobs) {
        (void)handle;
        if (!job->shared) continue;
        if (job->shared->name() == name) already_registered = true;
        if (job->shared->identity() == identity) state = job;
    }
    if (!name.empty() && named_object_claim(name, NamedObjectKind::Job, false) != NamedObjectClaim::Acquired) {
        (void)shared->release_handle(false);
        return NULL_HANDLE;
    }
    Handle handle = static_cast<Handle>(value);
    const auto granted = static_cast<u32>(access);
    const auto handle_flags = static_cast<u32>(flags);
    if (inherited) {
        if (!m_handle_table->allocate_at(handle, HandleType::Job, nullptr, handle_flags, granted)) {
            if (!name.empty() && !already_registered) named_object_unregister(name, NamedObjectKind::Job);
            (void)shared->release_handle(false);
            return NULL_HANDLE;
        }
    } else {
        handle = m_handle_table->allocate(HandleType::Job, nullptr, handle_flags, granted);
    }
    if (!state) {
        state = std::make_shared<JobState>();
        state->shared = std::move(shared);
    }
    m_jobs.emplace(handle, std::move(state));
    return handle;
}

std::string Kernel32ExtManager::prepare_inherited_job_handles(
    const std::optional<std::vector<Handle>>& selected) {
    std::vector<Handle> handles;
    {
        std::lock_guard lock(m_job_mutex);
        for (const auto& [handle, job] : m_jobs) {
            if (job->shared && (m_handle_table->get_flags(handle) & HandleFlags::Inherit) != 0 &&
                (!selected || std::find(selected->begin(), selected->end(), handle) != selected->end())) {
                handles.push_back(handle);
            }
        }
    }
    std::string result;
    for (const auto handle : handles) {
        const auto descriptor = prepare_job_transfer_descriptor(
            handle, m_handle_table->get_access(handle), true);
        if (!descriptor) continue;
        if (!result.empty()) result.push_back(';');
        result += *descriptor;
    }
    return result;
}

bool Kernel32ExtManager::import_inherited_job_handles(std::string_view descriptors) {
    while (!descriptors.empty()) {
        const auto end = descriptors.find(';');
        if (import_job_transfer_descriptor(descriptors.substr(0, end), true) == NULL_HANDLE) return false;
        if (end == std::string_view::npos) break;
        descriptors.remove_prefix(end + 1);
    }
    return true;
}

bool Kernel32ExtManager::watch_shared_job_member(u64 identity) {
    if (m_shutdown.load(std::memory_order_acquire)) return false;
    const auto current = ipc::current_job_process();
    auto shared = ipc::SharedJob::observe(identity, current);
    if (!shared) return false;
    auto state = std::make_shared<JobState>();
    state->shared = shared;
    {
        std::lock_guard lock(m_job_mutex);
        if (!m_shared_job_observers.insert(identity).second) return true;
        for (const auto& [handle, candidate] : m_jobs) {
            (void)handle;
            if (candidate->shared && candidate->shared->identity() == identity) {
                state = candidate;
                break;
            }
        }
        m_live_shared_jobs.try_emplace(identity, state);
        m_current_jobs.push_back(state);
    }
    const auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread observer([this, shared = std::move(shared), current, done] {
        while (!m_shutdown.load(std::memory_order_acquire)) {
            (void)shared->release_handle(true);
            if (const auto code = shared->pending_termination(current)) {
                record_current_job_usage();
                ipc::terminate_worker(*code);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        done->store(true, std::memory_order_release);
    });
    std::lock_guard lock(m_job_watchers_mutex);
    m_job_watchers.push_back(JobWatcher{std::move(observer), done});
    return true;
}

void Kernel32ExtManager::impl_AssignProcessToJobObject(Marshaler& m) {
    // BOOL AssignProcessToJobObject(HANDLE hJob, HANDLE hProcess)
    const Handle job_handle = static_cast<Handle>(m.arg(0));
    const Handle process_handle = static_cast<Handle>(m.arg(1));
    const auto job = job_from_handle(job_handle, kJobAssignProcess);
    if (!job) {
        m.set_return(0);
        return;
    }
    if (!add_job_member(job, process_handle)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    ipc::ipc_log(
        "AssignProcessToJobObject job=0x%x process=0x%x -> TRUE",
        static_cast<unsigned>(job_handle),
        static_cast<unsigned>(process_handle));
    m.set_return(1);
}

namespace {
/// The process ID a job completion packet carries (lpOverlapped of
/// JOB_OBJECT_MSG_NEW_PROCESS / EXIT_PROCESS / ABNORMAL_EXIT_PROCESS):
/// the member's Windows client ID (Learn JOBOBJECT_ASSOCIATE_COMPLETION_PORT,
/// "the process identifier"), never the host pid that tracks its liveness.
/// A watcher that passes it to OpenProcess must find the process.
u64 job_message_process_id(pid_t host_pid, const ipc::ProcessObject* process) {
    if (process != nullptr) {
        const u32 client = process->client_id.load(std::memory_order_acquire);
        if (client != 0) return client;
    }
    if (host_pid == ::getpid()) return ipc::guest_process_id();
    return ipc::windows_process_id_for_host(static_cast<u32>(host_pid));
}

template <typename Job>
const ipc::ProcessObject* member_process(const Job& job, pid_t pid) {
    for (const auto& member : job.members) {
        if (member.pid == pid) return member.process;
    }
    return nullptr;
}

ipc::JobProcess job_identity(pid_t host_pid, const ipc::ProcessObject* process) {
    const auto pid = static_cast<u32>(host_pid);
    return {ipc::host_process_start_filetime(pid).value_or(0), pid,
            static_cast<u32>(job_message_process_id(host_pid, process))};
}
}  // namespace

pid_t Kernel32ExtManager::pid_for_process_handle(Handle process_handle) const {
    if (process_handle == CURRENT_PROCESS_PSEUDO) return ::getpid();
    if (m_handle_table == nullptr ||
        m_handle_table->get_type(process_handle) != HandleType::Process) {
        return 0;
    }
    auto* process = m_handle_table->get_as<ipc::ProcessObject>(
        process_handle, HandleType::Process);
    return process != nullptr && process->pid > 0 ? process->pid : 0;
}

bool Kernel32ExtManager::add_job_member(const std::shared_ptr<JobState>& job,
                                        Handle process_handle) {
    const pid_t pid = pid_for_process_handle(process_handle);
    if (pid <= 0) return false;
    ipc::ProcessObject* process = nullptr;
    if (pid != ::getpid()) {
        process = m_handle_table->get_as<ipc::ProcessObject>(
            process_handle, HandleType::Process);
    }
    const bool already_exited =
        process != nullptr && process->exited.load(std::memory_order_acquire);
    const auto identity = job_identity(pid, process);
    if (job->shared) {
        bool inserted = false;
        if (job->shared->add_member(identity, inserted) != ipc::SharedJobStatus::Success) {
            return false;
        }
        if (!inserted) return true;
        const bool watching = pid == ::getpid()
            ? watch_shared_job_member(job->shared->identity())
            : ipc::remote_watch_shared_job(pid, job->shared->identity());
        if (!watching) {
            job->shared->remove_member(identity);
            return false;
        }
    }
    {
        std::lock_guard lock(m_job_mutex);
        for (const auto& member : job->members) {
            if (member.pid == pid) return true;  // already a member
        }
        JobMember member;
        member.pid = pid;
        member.process = process;
        member.exited = already_exited;
        member.identity = identity;
        if (!job->shared) {
            member.usage = ipc::sample_job_usage(identity);
            if (pid == ::getpid()) m_current_jobs.push_back(job);
        }
        job->members.push_back(member);
        if (job->shared) m_live_shared_jobs[job->shared->identity()] = job;
    }
    notify_job_new_process(job, pid);
    if (process == nullptr || already_exited) {
        return true;
    }
    sync_job_kill_on_close_links(job);
    // Watch the member so the job's completion port hears about its exit
    // (JOB_OBJECT_MSG_EXIT_PROCESS / ACTIVE_PROCESS_ZERO, s4_job_probe).
    std::weak_ptr<JobState> weak = job;
    const auto cancel = job->watch_cancel;
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread watcher([this, weak, process, pid, identity, cancel, done] {
        const u32 waiter_tid = 0xE8000000u | (static_cast<u32>(pid) & 0x07FFFFFFu);
        ThreadManager::set_current_thread_id(waiter_tid);
        const u64 exit_event = process->exit_event;
        if (exit_event != 0) {
            (void)ntsync::global().wait(&exit_event, 1, false,
                                        ntsync::INFINITE_TIMEOUT, waiter_tid,
                                        cancel.get());
        }
        if (!cancel->load(std::memory_order_acquire)) {
            if (auto job_state = weak.lock()) {
                if (job_state->shared) {
                    auto usage = ipc::sample_job_usage(identity);
                    if (process->times_cached.load(std::memory_order_acquire)) {
                        ipc::merge_job_usage(usage, {
                            process->user_filetime.load(std::memory_order_relaxed),
                            process->kernel_filetime.load(std::memory_order_relaxed), 0});
                    }
                    job_state->shared->record_usage(identity, usage);
                    (void)job_state->shared->mark_exited(
                        identity, process->exit_code.load(std::memory_order_acquire));
                }
                on_job_member_exit(job_state, pid,
                                   process->exit_code.load(std::memory_order_acquire));
            }
        }
        done->store(true, std::memory_order_release);
    });
    std::vector<std::thread> finished;
    {
        std::lock_guard lock(m_job_watchers_mutex);
        for (auto it = m_job_watchers.begin(); it != m_job_watchers.end();) {
            if (it->done->load(std::memory_order_acquire)) {
                finished.push_back(std::move(it->thread));
                it = m_job_watchers.erase(it);
            } else {
                ++it;
            }
        }
        m_job_watchers.push_back(JobWatcher{std::move(watcher), done});
    }
    for (auto& t : finished) {
        if (t.joinable()) t.join();
    }
    return true;
}

void Kernel32ExtManager::on_job_member_exit(const std::shared_ptr<JobState>& job,
                                            pid_t pid, u32 exit_code) {
    u32 port = 0;
    u64 key = 0;
    u64 message_pid = 0;
    bool post_exit = false;
    bool post_zero = false;
    {
        std::lock_guard lock(m_job_mutex);
        JobMember* member = nullptr;
        for (auto& candidate : job->members) {
            if (candidate.pid == pid) member = &candidate;
        }
        if (member == nullptr || member->exited) return;
        member->exited = true;
        if (member->kill_link_fd >= 0) {
            // The member is gone; nothing is listening on the link.
            (void)::close(member->kill_link_fd);
            member->kill_link_fd = -1;
        }
        // A member ended by TerminateJobObject or job close gets no exit
        // message of its own (s4_job_probe after_terminate: only msg 4).
        post_exit = !member->killed;
        u32 active = 0;
        for (const auto& candidate : job->members) {
            if (!candidate.exited) ++active;
        }
        post_zero = active == 0;
        if (post_zero && job->shared) m_live_shared_jobs.erase(job->shared->identity());
        port = job->completion_port;
        key = job->completion_key;
        message_pid = job_message_process_id(pid, member->process);
    }
    if (port == 0) return;
    // winnt.h JOB_OBJECT_MSG_*: EXIT_PROCESS 7, ABNORMAL_EXIT_PROCESS 8 (an
    // exit code that is an error NTSTATUS, e.g. an unhandled exception),
    // ACTIVE_PROCESS_ZERO 4 (lpOverlapped 0).
    constexpr u32 kMsgActiveProcessZero = 4;
    constexpr u32 kMsgExitProcess = 7;
    constexpr u32 kMsgAbnormalExitProcess = 8;
    if (post_exit) {
        const u32 msg = (exit_code & 0xC0000000u) == 0xC0000000u
            ? kMsgAbnormalExitProcess : kMsgExitProcess;
        (void)enqueue_completion_packet(
            port, CompletionEntry{msg, key, message_pid, 0, 0});
    }
    if (post_zero) {
        (void)enqueue_completion_packet(
            port, CompletionEntry{kMsgActiveProcessZero, key, 0, 0, 0});
    }
}

void Kernel32ExtManager::impl_IsProcessInJob(Marshaler& m) {
    // BOOL IsProcessInJob(HANDLE ProcessHandle, HANDLE JobHandle, PBOOL Result)
    // Learn: JobHandle NULL tests membership in any job; otherwise that job.
    const Handle process_handle = static_cast<Handle>(m.arg(0));
    const Handle job_handle = static_cast<Handle>(m.arg(1));
    const GuestAddr result_ptr = m.arg_ptr(2);
    if (result_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const bool valid_process =
        process_handle == CURRENT_PROCESS_PSEUDO ||
        (m_handle_table != nullptr &&
         m_handle_table->get_type(process_handle) == HandleType::Process);
    if (!valid_process) {
        (void)m.memory().write_u32(result_ptr, 0);
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }

    const pid_t pid = pid_for_process_handle(process_handle);
    auto contains = [pid](const JobState& job) {
        if (job.shared) {
            const auto identity = job_identity(pid, nullptr);
            const auto members = job.shared->members();
            return std::any_of(members.begin(), members.end(), [&](const auto& member) {
                return member.process.host_pid == identity.host_pid &&
                       member.process.start_time == identity.start_time;
            });
        }
        for (const auto& member : job.members) {
            if (member.pid == pid) return true;
        }
        return false;
    };
    bool in_job = false;
    {
        std::lock_guard lock(m_job_mutex);
        if (job_handle == 0) {
            in_job = std::ranges::any_of(m_current_jobs, [&](const auto& job) { return contains(*job); });
            for (const auto& [handle, job] : m_jobs) {
                (void)handle;
                if (in_job || (job && contains(*job))) {
                    in_job = true;
                    break;
                }
            }
            if (!in_job) {
                for (const auto& [identity, job] : m_live_shared_jobs) {
                    (void)identity;
                    if (contains(*job)) {
                        in_job = true;
                        break;
                    }
                }
            }
        } else {
            const auto found = m_jobs.find(job_handle);
            if (found == m_jobs.end() || !found->second ||
                (m_handle_table->get_access(job_handle) & kJobQuery) == 0) {
                (void)m.memory().write_u32(result_ptr, 0);
                set_last_error(found == m_jobs.end() || !found->second
                    ? error_codes::ERROR_INVALID_HANDLE : error_codes::ERROR_ACCESS_DENIED);
                m.set_return(0);
                return;
            }
            in_job = contains(*found->second);
        }
    }
    (void)m.memory().write_u32(result_ptr, in_job ? 1u : 0u);
    m.set_return(1);
}

void Kernel32ExtManager::impl_QueryInformationJobObject(Marshaler& m) {
    const Handle handle = static_cast<Handle>(m.arg(0));
    const u32 info_class = static_cast<u32>(m.arg(1));
    const GuestAddr info = m.arg_ptr(2);
    const u32 len = static_cast<u32>(m.arg(3));
    const GuestAddr ret_len = m.arg_ptr(4);
    if (info_class == 1) { // JobObjectBasicAccountingInformation
        query_job_accounting(m, handle, info, len, ret_len);
        return;
    }
    const auto job = job_from_handle(handle, kJobQuery, true);
    if (!job) {
        if (ret_len != 0 && !m.cpu_is_64bit()) (void)m.write_u32(ret_len, 0);
        m.set_return(0);
        return;
    }
    std::vector<u8> value;
    ipc::JobSettings shared_settings;
    if (job->shared && !job->shared->read_settings(shared_settings)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    if (info_class == 9) { // JobObjectExtendedLimitInformation
        std::lock_guard lock(m_job_mutex);
        value = job->shared ? std::vector<u8>(shared_settings.extended_limits.begin(),
                                              shared_settings.extended_limits.end())
                            : job->extended_limits;
        value = transcode_extended_limits(std::move(value), true, m.cpu_is_64bit());
    } else if (info_class == 4) { // JobObjectBasicUIRestrictions
        std::lock_guard lock(m_job_mutex);
        value.resize(4);
        const u32 restrictions = job->shared ? shared_settings.ui_restrictions : job->ui_restrictions;
        std::memcpy(value.data(), &restrictions, sizeof(restrictions));
    } else {
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(0);
        return;
    }
    if (ret_len != 0) {
        (void)m.write_u32(ret_len, static_cast<u32>(value.size()));
    }
    if (info == 0 || len < value.size() ||
        m.memory().write_bytes(info, value.data(), value.size()).is_err()) {
        set_last_error(info == 0 || len < value.size()
            ? error_codes::ERROR_BAD_LENGTH
            : error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    ipc::ipc_log(
        "QueryInformationJobObject h=0x%x class=%u -> TRUE len=%zu",
        static_cast<unsigned>(handle), info_class, value.size());
    m.set_return(1);
}

void Kernel32ExtManager::query_job_accounting(Marshaler& m, Handle handle,
                                               GuestAddr info, u32 length, GuestAddr returned) {
    // SDK JOBOBJECT_BASIC_ACCOUNTING_INFORMATION has the same layout on
    // x86 and x64. job_accounting_probe checks size, offsets and class ID.
    constexpr u32 size = 48;
    const auto fail = [&](u32 error) {
        if (returned && !m.cpu_is_64bit()) (void)m.write_u32(returned, 0);
        set_last_error(error);
        m.set_return(0);
    };
    const auto job = job_from_handle(handle, kJobQuery, true);
    if (!job) return fail(get_last_error());
    if (length < size) return fail(error_codes::ERROR_BAD_LENGTH);
    if (!info) return fail(error_codes::ERROR_NOACCESS);

    ipc::JobAccounting accounting;
    if (job->shared) {
        if (!job->shared->read_accounting(accounting)) return fail(error_codes::ERROR_INVALID_HANDLE);
    } else {
        std::lock_guard lock(m_job_mutex);
        accounting.total_processes = static_cast<u32>(job->members.size());
        for (auto& member : job->members) {
            ipc::merge_job_usage(member.usage, ipc::sample_job_usage(member.identity));
            const auto* process = member.process;
            if (process && process->times_cached.load(std::memory_order_acquire)) {
                ipc::merge_job_usage(member.usage, {
                    process->user_filetime.load(std::memory_order_relaxed),
                    process->kernel_filetime.load(std::memory_order_relaxed), 0});
            }
            if (!member.exited && (!process || !process->exited.load(std::memory_order_acquire))) {
                ++accounting.active_processes;
            }
            ipc::add_job_usage(accounting.total, member.usage);
            if (member.in_accounting_period) ipc::add_job_usage(accounting.period, member.usage);
        }
    }

    const std::array<u64, 4> times{accounting.total.user_time, accounting.total.kernel_time,
                                  accounting.period.user_time, accounting.period.kernel_time};
    const std::array<u32, 4> counts{static_cast<u32>(accounting.total.page_faults),
        accounting.total_processes, accounting.active_processes, accounting.terminated_by_limit};
    std::array<u8, size> bytes{};
    std::memcpy(bytes.data(), times.data(), sizeof(times));
    std::memcpy(bytes.data() + sizeof(times), counts.data(), sizeof(counts));
    if (m.memory().write_bytes(info, bytes.data(), bytes.size()).is_err() ||
        (returned && m.write_u32(returned, size).is_err())) {
        return fail(error_codes::ERROR_NOACCESS);
    }
    ipc::ipc_log("QueryInformationJobObject accounting h=0x%x active=%u total=%u",
                 static_cast<unsigned>(handle), accounting.active_processes, accounting.total_processes);
    m.set_return(1);
}

void Kernel32ExtManager::record_current_job_usage() {
    std::lock_guard lock(m_job_mutex);
    if (m_current_jobs.empty()) return;
    const auto process = ipc::current_job_process();
    const auto usage = ipc::sample_job_usage(process);
    for (const auto& job : m_current_jobs) {
        if (job->shared) job->shared->record_usage(process, usage);
    }
}
void Kernel32ExtManager::impl_SetInformationJobObject(Marshaler& m) {
    const Handle handle = static_cast<Handle>(m.arg(0));
    const u32 info_class = static_cast<u32>(m.arg(1));
    const GuestAddr info = m.arg_ptr(2);
    const u32 len = static_cast<u32>(m.arg(3));
    const auto job = job_from_handle(handle, kJobSetAttributes);
    if (!job) {
        m.set_return(0);
        return;
    }
    constexpr u32 JobObjectAssociateCompletionPortInformation = 7;
    const u32 required =
        info_class == 9 ? (m.cpu_is_64bit() ? kExtendedLimits64Size : kExtendedLimits32Size)
        : info_class == 4 ? 4u
        : info_class == JobObjectAssociateCompletionPortInformation
            ? (m.cpu_is_64bit() ? 16u : 8u)
            : 0u;
    if (required == 0) {
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(0);
        return;
    }
    std::vector<u8> value(required);
    if (info == 0 || len < required ||
        m.memory().read_bytes(info, value.data(), value.size()).is_err()) {
        set_last_error(info == 0 || len < required
            ? error_codes::ERROR_BAD_LENGTH
            : error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    std::vector<pid_t> existing_processes;
    if (info_class == JobObjectAssociateCompletionPortInformation) {
        const u64 completion_key = m.cpu_is_64bit()
            ? m.memory().read_u64(info).value_or(0)
            : m.memory().read_u32(info).value_or(0);
        const u32 completion_port = static_cast<u32>(
            m.cpu_is_64bit()
                ? m.memory().read_u64(info + 8).value_or(0)
                : m.memory().read_u32(info + 4).value_or(0));
        {
            std::lock_guard<std::mutex> lock(m_iocp_registry_mutex);
            if (completion_port == 0 ||
                !m_iocp_ports.contains(completion_port)) {
                set_last_error(error_codes::ERROR_INVALID_HANDLE);
                m.set_return(0);
                return;
            }
        }
        {
            std::lock_guard lock(m_job_mutex);
            if (job->completion_port != 0) {
                set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                m.set_return(0);
                return;
            }
            job->completion_port = completion_port;
            job->completion_key = completion_key;
            for (const auto& member : job->members) {
                existing_processes.push_back(member.pid);
            }
        }
    } else if (job->shared) {
        ipc::JobSettings settings;
        if (info_class == 9) {
            const auto encoded = transcode_extended_limits(std::move(value), m.cpu_is_64bit(), true);
            std::copy(encoded.begin(), encoded.end(), settings.extended_limits.begin());
        } else {
            std::memcpy(&settings.ui_restrictions, value.data(), sizeof(u32));
        }
        if (!job->shared->write_settings(settings, info_class == 9)) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
            return;
        }
    } else {
        std::lock_guard lock(m_job_mutex);
        if (info_class == 9) {
            if (ipc::resets_job_accounting_period(value)) {
                for (auto& member : job->members) {
                    if (member.exited || (member.process && member.process->exited.load(std::memory_order_acquire))) {
                        member.in_accounting_period = false;
                    }
                }
            }
            job->extended_limits = transcode_extended_limits(std::move(value), m.cpu_is_64bit(), true);
        } else {
            std::memcpy(&job->ui_restrictions, value.data(), sizeof(u32));
        }
    }
    if (info_class == 9 && !job->shared) {
        // JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE may have been set or cleared
        // for processes already in the job.
        sync_job_kill_on_close_links(job);
    }
    for (const pid_t pid : existing_processes) {
        notify_job_new_process(job, pid);
    }
    ipc::ipc_log(
        "SetInformationJobObject h=0x%x class=%u len=%u -> TRUE",
        static_cast<unsigned>(handle), info_class, required);
    m.set_return(1);
}

void Kernel32ExtManager::notify_job_new_process(
    const std::shared_ptr<JobState>& job, pid_t pid) {
    if (!job || pid <= 0) return;
    u32 port_handle = 0;
    u64 completion_key = 0;
    u64 message_pid = 0;
    {
        std::lock_guard lock(m_job_mutex);
        if (job->completion_port == 0 || job->notified_processes.contains(pid)) {
            return;
        }
        port_handle = job->completion_port;
        completion_key = job->completion_key;
        message_pid = job_message_process_id(pid, member_process(*job, pid));
        job->notified_processes.insert(pid);
    }
    constexpr u32 JOB_OBJECT_MSG_NEW_PROCESS = 6;
    if (!enqueue_completion_packet(
            port_handle,
            CompletionEntry{JOB_OBJECT_MSG_NEW_PROCESS, completion_key,
                            message_pid, 0, 0})) {
        std::lock_guard lock(m_job_mutex);
        job->notified_processes.erase(pid);
    }
}

bool Kernel32ExtManager::job_kills_on_close(const JobState& job) const {
    // JOBOBJECT_EXTENDED_LIMIT_INFORMATION begins with the basic limits;
    // LimitFlags is at offset 16 on both bitnesses (two LARGE_INTEGERs).
    constexpr u32 JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE = 0x00002000;
    if (job.extended_limits.size() < 20) return false;
    u32 flags = 0;
    std::memcpy(&flags, job.extended_limits.data() + 16, sizeof(flags));
    return (flags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) != 0;
}

void Kernel32ExtManager::terminate_job_members(const std::shared_ptr<JobState>& job,
                                               u32 exit_code, bool include_self) {
    if (job->shared) {
        const auto live = job->shared->request_termination(exit_code);
        terminate_shared_job_processes(live, exit_code, include_self);
        return;
    }
    std::vector<ipc::ProcessObject*> targets;
    bool self_member = false;
    {
        std::lock_guard lock(m_job_mutex);
        for (auto& member : job->members) {
            if (member.exited) continue;
            if (member.process == nullptr) {
                self_member = true;
                continue;
            }
            member.killed = true;
            targets.push_back(member.process);
        }
    }
    for (auto* process : targets) {
        (void)ipc::terminate_process(*process, exit_code);
    }
    if (include_self && self_member && m_process_manager != nullptr) {
        m_process_manager->exit_process(exit_code);
    }
}

void Kernel32ExtManager::terminate_shared_job_processes(
        std::span<const ipc::JobProcess> processes, u32 exit_code, bool include_self) {
    bool terminate_self = false;
    for (const auto& member : processes) {
        if (!ipc::job_process_alive(member)) continue;
        if (member.host_pid == static_cast<u32>(::getpid())) {
            terminate_self = include_self;
            continue;
        }
        // Every member owns an observer on this generation. It publishes
        // the recorded Windows code through its own exit channel, even if
        // this process did not create it or exits before the member reacts.
    }
    if (terminate_self) {
        record_current_job_usage();
        ipc::terminate_worker(exit_code);
    }
}

void Kernel32ExtManager::impl_TerminateJobObject(Marshaler& m) {
    // BOOL TerminateJobObject(HANDLE hJob, UINT uExitCode): every process in
    // the job ends with uExitCode (s4_job_probe terminate_job code=55); the
    // owner's port then gets ACTIVE_PROCESS_ZERO and no per-process exit
    // message.
    const Handle handle = static_cast<Handle>(m.arg(0));
    const u32 exit_code = m.arg32(1);
    const auto job = job_from_handle(handle, kJobTerminate);
    if (!job) {
        m.set_return(0);
        return;
    }
    terminate_job_members(job, exit_code, /*include_self=*/true);
    m.set_return(1);
}

bool Kernel32ExtManager::on_job_handle_close(Handle handle) {
    std::shared_ptr<JobState> job;
    std::vector<ipc::JobProcess> kill;
    bool last = false;
    {
        std::lock_guard lock(m_job_mutex);
        const auto found = m_jobs.find(handle);
        if (found == m_jobs.end()) return true;
        job = std::move(found->second);
        m_jobs.erase(found);
        last = true;
        for (const auto& [other, state] : m_jobs) {
            (void)other;
            if (state == job) {
                last = false;
                break;
            }
        }
        if (job && job->shared) {
            kill = job->shared->release_handle(false);
            if (last && !job->shared->name().empty()) {
                named_object_unregister(job->shared->name(), NamedObjectKind::Job);
            }
        }
    }
    if (job && job->shared) {
        terminate_shared_job_processes(kill, 0, /*include_self=*/!m_shutdown.load());
        return true;
    }
    if (!last || !job) return true;
    // The job object goes away with its last handle (a duplicate keeps it:
    // kill_on_close_first_handle). JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE then
    // ends every member with exit code 0 (kill_on_close_last_handle code=0).
    if (job_kills_on_close(*job)) {
        terminate_job_members(job, 0, /*include_self=*/false);
    }
    {
        std::lock_guard lock(m_job_mutex);
        if (std::ranges::find(m_current_jobs, job) != m_current_jobs.end()) return true;
    }
    close_job_kill_on_close_links(*job);
    job->watch_cancel->store(true, std::memory_order_release);
    ntsync::global().notify_waiters();
    return true;
}

void Kernel32ExtManager::sync_job_kill_on_close_links(
    const std::shared_ptr<JobState>& job) {
    // Learn (JOBOBJECT_BASIC_LIMIT_INFORMATION): KILL_ON_JOB_CLOSE terminates
    // every process in the job when the last job handle is closed. Closing
    // that handle in this process is on_job_handle_close/begin_shutdown; the
    // link covers this process ending without running either (SIGKILL from a
    // peer's TerminateProcess, a crash).
    if (!job || job->shared) return;
    struct Pending {
        pid_t pid;
        ipc::ProcessObject* process;
    };
    std::vector<Pending> to_link;
    std::vector<int> to_release;
    {
        std::lock_guard lock(m_job_mutex);
        const bool kills = job_kills_on_close(*job);
        for (auto& member : job->members) {
            if (member.process == nullptr) continue;
            if (kills && !member.exited && member.kill_link_fd < 0 &&
                !member.linking) {
                member.linking = true;
                to_link.push_back({member.pid, member.process});
            } else if (!kills && member.kill_link_fd >= 0) {
                to_release.push_back(member.kill_link_fd);
                member.kill_link_fd = -1;
            }
        }
    }
    for (const int fd : to_release) ipc::release_job_kill_on_close_link(fd);

    // A member CreateProcess just started (suspended) publishes its endpoint
    // only once loaded, so the link is made off the caller's thread:
    // AssignProcessToJobObject and SetInformationJobObject do not wait.
    std::weak_ptr<JobState> weak = job;
    for (const Pending& pending : to_link) {
        const auto cancel = job->watch_cancel;
        auto done = std::make_shared<std::atomic<bool>>(false);
        std::thread linker([this, weak, pending, cancel, done] {
            const auto wanted = [&] {
                return !cancel->load(std::memory_order_acquire) &&
                       !pending.process->exited.load(
                           std::memory_order_acquire);
            };
            const int fd =
                ipc::remote_link_job_kill_on_close(pending.pid, wanted);
            bool stored = false;
            if (auto state = weak.lock()) {
                std::lock_guard lock(m_job_mutex);
                for (auto& member : state->members) {
                    if (member.pid != pending.pid) continue;
                    member.linking = false;
                    if (fd >= 0 && wanted() && !member.exited &&
                        member.kill_link_fd < 0 &&
                        job_kills_on_close(*state)) {
                        member.kill_link_fd = fd;
                        stored = true;
                    }
                    break;
                }
            }
            if (fd < 0) {
                ipc::ipc_log("job kill-on-close link to pid=%d not made",
                             static_cast<int>(pending.pid));
            } else if (!stored) {
                // Not needed any more (the member exited, the limit was
                // cleared, or the job closed): a plain close would kill the
                // member, so release it.
                ipc::release_job_kill_on_close_link(fd);
            }
            done->store(true, std::memory_order_release);
        });
        std::vector<std::thread> finished;
        {
            std::lock_guard lock(m_job_watchers_mutex);
            for (auto it = m_job_watchers.begin(); it != m_job_watchers.end();) {
                if (it->done->load(std::memory_order_acquire)) {
                    finished.push_back(std::move(it->thread));
                    it = m_job_watchers.erase(it);
                } else {
                    ++it;
                }
            }
            m_job_watchers.push_back(JobWatcher{std::move(linker), done});
        }
        for (auto& t : finished) {
            if (t.joinable()) t.join();
        }
    }
}

void Kernel32ExtManager::close_job_kill_on_close_links(JobState& job) {
    std::vector<int> links;
    bool kills = false;
    {
        std::lock_guard lock(m_job_mutex);
        kills = job_kills_on_close(job);
        for (auto& member : job.members) {
            if (member.kill_link_fd >= 0) {
                links.push_back(member.kill_link_fd);
                member.kill_link_fd = -1;
            }
        }
    }
    for (const int fd : links) {
        if (kills) {
            (void)::close(fd);
        } else {
            ipc::release_job_kill_on_close_link(fd);
        }
    }
}

} // namespace vitreo::winapi::kernel32
