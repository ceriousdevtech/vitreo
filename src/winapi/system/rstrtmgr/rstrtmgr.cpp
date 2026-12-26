// SPDX-License-Identifier: LGPL-2.1-only

/// @file rstrtmgr.cpp
/// @brief Restart Manager sessions, detection, shutdown/restart and filters.
///
/// Every rule below is from Microsoft Learn (restartmanager.h reference and
/// "Guidelines for Applications") or measured on winoracle; the probe row
/// names cited are lines of tools/oracle_probe/rstrtmgr_probe{32,64}.expected.

#include "winapi/system/rstrtmgr/rstrtmgr.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include <vitreo/diagnostics.hpp>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <signal.h>
#include <sstream>
#include <sys/file.h>
#include <unistd.h>

namespace vitreo::winapi::inline rstrtmgr {

namespace {

constexpr u32 kStateRegistering = 0;
constexpr u32 kStateShutdown = 1;
constexpr u32 kStateRestarted = 2;
constexpr u32 kMaskBits = kRmStatusShutdownMasked | kRmStatusRestartMasked;

std::string lower_ascii(std::string text) {
    for (char& ch : text) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return text;
}

bool iequals(const std::string& a, const std::string& b) {
    return a.size() == b.size() && lower_ascii(a) == lower_ascii(b);
}

std::string normalize_path(const std::string& path) {
    std::string out = path;
    for (char& ch : out) {
        if (ch == '/') ch = '\\';
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    }
    return out;
}

bool host_pid_alive(u32 pid) {
    if (pid == 0) return false;
    return ::kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
}

/// Floor(k * 100 / steps): RmShutdown reports 12 steps (8,16,25,...,100),
/// RmRestart 4 (25,50,75,100) -- shutdown_gui / restart_gui progress rows.
u32 percent(u32 step, u32 steps) { return step * 100u / steps; }

}  // namespace

bool rm_same_path(const std::string& a, const std::string& b) {
    return !a.empty() && normalize_path(a) == normalize_path(b);
}

RestartManager::RestartManager(RmSystem& system, std::string store_dir)
    : m_system(system), m_store_dir(std::move(store_dir)) {}

// ---------------------------------------------------------------------------
// Session store: one file per session, "<key>.session", read and rewritten
// whole under flock. Text lines: "owner <host pid>", "state <n>",
// "F <path>", "A <pid> <filetime>", "S <service>" (UTF-8).
// ---------------------------------------------------------------------------

std::string RestartManager::record_path(const std::string& key) const {
    return m_store_dir + "/" + key + ".session";
}

namespace {

bool parse_record(const std::string& text, RmSessionRecord& record) {
    std::istringstream in(text);
    std::string line;
    bool owner = false;
    while (std::getline(in, line)) {
        if (line.rfind("owner ", 0) == 0) {
            record.owner_host_pid = static_cast<u32>(std::strtoul(line.c_str() + 6, nullptr, 10));
            owner = true;
        } else if (line.rfind("state ", 0) == 0) {
            record.state = static_cast<u32>(std::strtoul(line.c_str() + 6, nullptr, 10));
        } else if (line.rfind("F ", 0) == 0) {
            record.files.push_back(line.substr(2));
        } else if (line.rfind("S ", 0) == 0) {
            record.services.push_back(line.substr(2));
        } else if (line.rfind("A ", 0) == 0) {
            char* end = nullptr;
            const u32 pid = static_cast<u32>(std::strtoul(line.c_str() + 2, &end, 10));
            const u64 time = std::strtoull(end, nullptr, 10);
            record.apps.emplace_back(pid, time);
        }
    }
    return owner;
}

std::string format_record(const RmSessionRecord& record) {
    std::string out = "owner " + std::to_string(record.owner_host_pid) + "\n";
    out += "state " + std::to_string(record.state) + "\n";
    for (const auto& file : record.files) out += "F " + file + "\n";
    for (const auto& [pid, time] : record.apps)
        out += "A " + std::to_string(pid) + " " + std::to_string(time) + "\n";
    for (const auto& service : record.services) out += "S " + service + "\n";
    return out;
}

std::string read_fd(int fd) {
    std::string text;
    (void)::lseek(fd, 0, SEEK_SET);
    char buf[4096];
    for (;;) {
        const ssize_t got = ::read(fd, buf, sizeof buf);
        if (got <= 0) break;
        text.append(buf, static_cast<usize>(got));
    }
    return text;
}

bool write_fd(int fd, const std::string& text) {
    if (::ftruncate(fd, 0) != 0 || ::lseek(fd, 0, SEEK_SET) != 0) return false;
    usize done = 0;
    while (done < text.size()) {
        const ssize_t put = ::write(fd, text.data() + done, text.size() - done);
        if (put <= 0) return false;
        done += static_cast<usize>(put);
    }
    return true;
}

}  // namespace

usize RestartManager::live_sessions() {
    usize live = 0;
    DIR* dir = ::opendir(m_store_dir.c_str());
    if (dir == nullptr) return 0;
    while (const dirent* entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name.size() < 8 || name.compare(name.size() - 8, 8, ".session") != 0) continue;
        RmSessionRecord record;
        if (!read_record(name.substr(0, name.size() - 8), record)) continue;
        if (host_pid_alive(record.owner_host_pid)) {
            ++live;
        } else {
            // The primary installer died without RmEndSession: its session
            // ended with it.
            (void)::unlink((m_store_dir + "/" + name).c_str());
        }
    }
    ::closedir(dir);
    return live;
}

bool RestartManager::read_record(const std::string& key, RmSessionRecord& record) {
    const int fd = ::open(record_path(key).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    (void)::flock(fd, LOCK_SH);
    const std::string text = read_fd(fd);
    ::close(fd);
    return parse_record(text, record);
}

bool RestartManager::update_record(const std::string& key,
                                   const std::function<u32(RmSessionRecord&)>& edit,
                                   u32& result) {
    const int fd = ::open(record_path(key).c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    (void)::flock(fd, LOCK_EX);
    RmSessionRecord record;
    if (!parse_record(read_fd(fd), record) || !host_pid_alive(record.owner_host_pid)) {
        ::close(fd);
        return false;
    }
    result = edit(record);
    if (result == rm_error::kSuccess && !write_fd(fd, format_record(record))) {
        result = rm_error::kWriteFault;
    }
    ::close(fd);
    return true;
}

bool RestartManager::create_record(const std::string& key) {
    std::error_code ec;
    std::filesystem::create_directories(m_store_dir, ec);
    const int fd = ::open(record_path(key).c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    RmSessionRecord record;
    record.owner_host_pid = static_cast<u32>(::getpid());
    const bool ok = write_fd(fd, format_record(record));
    ::close(fd);
    return ok;
}

void RestartManager::remove_record(const std::string& key) {
    (void)::unlink(record_path(key).c_str());
}

// ---------------------------------------------------------------------------
// Sessions
// ---------------------------------------------------------------------------

std::optional<RestartManager::HandleEntry> RestartManager::lookup(u32 handle) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_handles.find(handle);
    if (it == m_handles.end()) return std::nullopt;
    return it->second;
}

std::shared_ptr<RestartManager::Primary> RestartManager::primary_state(const std::string& key) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_primaries.find(key);
    return it == m_primaries.end() ? nullptr : it->second;
}

u32 RestartManager::start_session(u32& handle, std::string& key) {
    std::lock_guard<std::mutex> lock(m_mutex);
    // limit opened=64 rc=353.
    if (live_sessions() >= kRmMaxSessions) return rm_error::kMaxSessionsReached;
    // The key is a GUID's 16 bytes as 32 lowercase hex digits (start keylen=32
    // hex=1 upper=0); a fresh one per session (start2 keys_differ=1).
    for (int attempt = 0; attempt < 8; ++attempt) {
        u8 guid[16];
        ::arc4random_buf(guid, sizeof guid);
        char text[33];
        for (int i = 0; i < 16; ++i) std::snprintf(text + i * 2, 3, "%02x", guid[i]);
        key.assign(text, 32);
        if (create_record(key)) {
            // Handles count up from 0 in each process and are never reused
            // (start handle=0, start2 handle_delta=1, limit_after_end
            // handle_reused=0).
            handle = m_next_handle++;
            m_handles[handle] = HandleEntry{key, true};
            m_primaries[key] = std::make_shared<Primary>();
            return rm_error::kSuccess;
        }
    }
    return rm_error::kWriteFault;
}

u32 RestartManager::join_session(u32& handle, const std::string& key_in) {
    // The key compares case-insensitively (join_upper rc=0); anything that
    // names no live session cannot be validated (join_bogus / join_short /
    // join_ended rc=1219).
    const std::string key = lower_ascii(key_in);
    bool valid = key.size() == kCchRmSessionKey &&
                 std::all_of(key.begin(), key.end(),
                             [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
    RmSessionRecord record;
    if (valid) valid = read_record(key, record) && host_pid_alive(record.owner_host_pid);
    if (!valid) {
        handle = 0xFFFFFFFFu;  // join_bogus2 handle=0xffffffff
        return rm_error::kSessionCredentialConflict;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    handle = m_next_handle++;  // join distinct=1, join_twice distinct=1
    m_handles[handle] = HandleEntry{key, false};
    return rm_error::kSuccess;
}

u32 RestartManager::end_session(u32 handle) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_handles.find(handle);
    if (it == m_handles.end()) return rm_error::kInvalidHandle;  // end_again / end_invalid
    if (it->second.primary) {
        remove_record(it->second.key);
        m_primaries.erase(it->second.key);
    }
    m_handles.erase(it);
    return rm_error::kSuccess;
}

u32 RestartManager::register_resources(u32 handle, const std::vector<std::string>& files,
                                       const std::vector<std::pair<u32, u64>>& apps,
                                       const std::vector<std::string>& services) {
    const auto entry = lookup(handle);
    if (!entry) return rm_error::kInvalidHandle;
    u32 result = rm_error::kSuccess;
    const bool found = update_record(entry->key, [&](RmSessionRecord& record) -> u32 {
        // RmRegisterResources after RmShutdown or RmRestart is out of
        // sequence (register_after_refuse / register_after_restart rc=776).
        if (record.state != kStateRegistering) return rm_error::kRequestOutOfSequence;
        for (const auto& file : files) {
            if (std::none_of(record.files.begin(), record.files.end(),
                             [&](const std::string& known) { return rm_same_path(known, file); }))
                record.files.push_back(file);
        }
        for (const auto& app : apps) {
            if (std::find(record.apps.begin(), record.apps.end(), app) == record.apps.end())
                record.apps.push_back(app);
        }
        for (const auto& service : services) {
            if (std::none_of(record.services.begin(), record.services.end(),
                             [&](const std::string& known) { return iequals(known, service); }))
                record.services.push_back(service);
        }
        return rm_error::kSuccess;
    }, result);
    // A secondary whose primary ended can no longer reach the session.
    if (!found) return rm_error::kSessionCredentialConflict;
    return result;
}

// ---------------------------------------------------------------------------
// Detection
// ---------------------------------------------------------------------------

u32 RestartManager::filter_status(const RmRow& row, const std::vector<RmFilter>& filters) const {
    u32 bits = 0;
    for (const auto& filter : filters) {
        bool match = false;
        if (filter.trigger == kRmFilterTriggerFile) {
            match = !row.is_service && rm_same_path(filter.text, row.image_path);
        } else if (filter.trigger == kRmFilterTriggerProcess) {
            match = !row.is_service && row.pid == filter.pid;
        } else if (filter.trigger == kRmFilterTriggerService) {
            match = row.is_service && iequals(row.service_name, filter.text);
        }
        if (!match) continue;
        // list_filtered_noshutdown status=0xc1; list_filter_norestart 0x81.
        bits |= filter.action == kRmNoShutdown ? (kRmStatusShutdownMasked | kRmStatusRestartMasked)
                                               : kRmStatusRestartMasked;
    }
    return bits;
}

u32 RestartManager::refresh(const std::string& key, Primary& primary, u32& reasons) {
    RmSessionRecord record;
    if (!read_record(key, record)) return rm_error::kInvalidHandle;
    reasons = kRmRebootReasonNone;

    // A registered directory fails the whole query (list_dir rc=5); a
    // missing or relative path simply matches nothing (list_missing,
    // list_relative).
    std::vector<std::string> files;
    for (const auto& file : record.files) {
        const RmPathKind kind = m_system.classify_path(file);
        if (kind == RmPathKind::Directory) return rm_error::kAccessDenied;
        if (kind == RmPathKind::File) files.push_back(file);
    }

    const std::vector<RmProcess> processes = m_system.processes();
    const u32 self = m_system.current_pid();
    auto find_process = [&](u32 pid) -> const RmProcess* {
        for (const auto& process : processes)
            if (process.pid == pid) return &process;
        return nullptr;
    };

    std::vector<u32> detected;
    auto note = [&](u32 pid) {
        if (std::find(detected.begin(), detected.end(), pid) == detected.end()) detected.push_back(pid);
    };
    for (const auto& file : files)
        for (u32 pid : m_system.processes_using(file, processes)) note(pid);
    std::vector<std::pair<u32, u64>> dead_apps;
    for (const auto& [pid, time] : record.apps) {
        // A registered process is matched by its ID; the reported start time
        // is the process's own (list_child_app_wrong_time start_match=1).
        if (find_process(pid) != nullptr) note(pid);
        else dead_apps.emplace_back(pid, time);
    }
    std::vector<std::string> services = record.services;

    auto find_row = [&](bool is_service, u32 pid, const std::string& service) -> RmRow* {
        for (auto& row : primary.rows) {
            if (row.is_service != is_service) continue;
            if (is_service ? iequals(row.service_name, service) : row.pid == pid) return &row;
        }
        return nullptr;
    };
    auto service_row = [&](const std::string& name) {
        RmRow* row = find_row(true, 0, name);
        if (row == nullptr) {
            primary.rows.push_back(RmRow{});
            row = &primary.rows.back();
            row->is_service = true;
            row->service_name = name;
            row->status = kRmStatusRunning;
        }
        // raw_bogus_svc: pid 0, time 0, session 0, type 3, StoppedOther,
        // restartable. raw_eventlog_svc: pid, start time, display name, Running.
        const RmServiceFacts facts = m_system.service(name);
        row->type = kRmService;
        row->session_id = 0;
        row->restartable = true;
        row->app_name = facts.exists ? facts.display_name : std::string();
        row->live = facts.running;
        if (facts.running) {
            row->pid = facts.pid;
            row->start_time = facts.start_time;
            if ((row->status & (kRmStatusStopped | kRmStatusRestarted)) == 0)
                row->status = (row->status & kMaskBits) | kRmStatusRunning;
        } else {
            row->pid = 0;
            row->start_time = 0;
            if ((row->status & kRmStatusStopped) == 0)
                row->status = (row->status & kMaskBits) | kRmStatusStoppedOther;
        }
    };

    for (u32 pid : detected) {
        const RmProcess* process = find_process(pid);
        if (process == nullptr) continue;
        // A process that hosts running services is reported as those services.
        const auto hosted = pid == self ? std::vector<std::string>{} : m_system.services_in_process(pid);
        if (!hosted.empty()) {
            for (const auto& name : hosted) {
                if (std::none_of(services.begin(), services.end(),
                                 [&](const std::string& known) { return iequals(known, name); }))
                    services.push_back(name);
            }
            continue;
        }
        RmRow* row = find_row(false, pid, {});
        if (row == nullptr) {
            primary.rows.push_back(RmRow{});
            row = &primary.rows.back();
            row->pid = pid;
            row->status = kRmStatusRunning;
        }
        const RmAppFacts facts = m_system.app_facts(*process);
        row->start_time = process->start_time;
        row->app_name = facts.name;
        row->type = facts.type;
        row->session_id = facts.session_id;
        row->restartable = facts.restartable;
        row->host_pid = process->host_pid;
        row->image_path = process->image_path;
        row->live = true;
        row->self = pid == self;
        if (row->self) {
            // The caller itself: critical, never restartable, and a reboot
            // reason (list_self_exe type=1000 reasons=0x10).
            row->type = kRmCritical;
            row->restartable = false;
        }
    }
    for (const auto& [pid, time] : dead_apps) {
        RmRow* row = find_row(false, pid, {});
        if (row == nullptr) {
            primary.rows.push_back(RmRow{});
            row = &primary.rows.back();
            row->pid = pid;
            row->start_time = time;
            // raw_bogus_app: given pid/time, session -1, type 0, StoppedOther.
            row->type = kRmUnknownApp;
            row->session_id = kRmInvalidTsSession;
            row->status = kRmStatusStoppedOther;
        }
    }
    // Rows found earlier keep their place; a process that has gone since
    // reads Stopped when this session stopped it (after_shutdown_gui
    // status=0x2) and StoppedOther otherwise.
    for (auto& row : primary.rows) {
        if (row.is_service || !row.live) continue;
        const RmProcess* process = find_process(row.pid);
        if (process == nullptr || !m_system.process_alive(*process)) {
            row.live = false;
            if ((row.status & kRmStatusStopped) == 0)
                row.status = (row.status & kMaskBits) | kRmStatusStoppedOther;
        }
    }
    for (const auto& name : services) service_row(name);

    // Applications come before services (raw_bogus_both_first).
    std::stable_partition(primary.rows.begin(), primary.rows.end(),
                          [](const RmRow& row) { return !row.is_service; });
    for (auto& row : primary.rows) {
        row.status = (row.status & ~kMaskBits) | filter_status(row, primary.filters);
        if (row.self && row.live) reasons |= kRmRebootReasonDetectedSelf;
    }
    return rm_error::kSuccess;
}

u32 RestartManager::get_list(u32 handle, std::vector<RmRow>& rows, u32& reasons) {
    const auto entry = lookup(handle);
    if (!entry) return rm_error::kInvalidHandle;
    if (!entry->primary) return rm_error::kSessionCredentialConflict;  // join_getlist
    const auto primary = primary_state(entry->key);
    if (!primary) return rm_error::kInvalidHandle;
    const u32 rc = refresh(entry->key, *primary, reasons);
    if (rc == rm_error::kSuccess) rows = primary->rows;
    return rc;
}

// ---------------------------------------------------------------------------
// Shutdown and restart
// ---------------------------------------------------------------------------

u32 RestartManager::shutdown(u32 handle, u32 flags, const Progress& progress) {
    const auto entry = lookup(handle);
    if (!entry) return rm_error::kInvalidHandle;            // shutdown_invalid
    if (!entry->primary) return rm_error::kSessionCredentialConflict;  // join_shutdown
    const auto primary = primary_state(entry->key);
    if (!primary) return rm_error::kInvalidHandle;
    u32 rc = rm_error::kSuccess;
    if (!update_record(entry->key, [](RmSessionRecord& record) -> u32 {
            // After RmRestart the session is finished (shutdown_force rc=776
            // after restart_after_refuse).
            if (record.state == kStateRestarted) return rm_error::kRequestOutOfSequence;
            record.state = kStateShutdown;
            return rm_error::kSuccess;
        }, rc)) {
        return rm_error::kInvalidHandle;
    }
    if (rc != rm_error::kSuccess) return rc;
    primary->cancel.store(false);
    u32 step = 0;
    auto advance = [&](u32 until) {
        while (step < until) {
            ++step;
            if (progress) progress(percent(step, 12));
        }
    };
    // Unknown lActionFlags bits are ignored (shutdown_flags100_alone rc=0).
    const bool force = (flags & kRmForceShutdown) != 0;
    const bool only_registered = (flags & kRmShutdownOnlyRegistered) != 0;

    u32 reasons = 0;
    rc = refresh(entry->key, *primary, reasons);
    if (rc != rm_error::kSuccess) return rc;
    // The caller itself (or any process that needs a reboot) blocks every
    // action (shutdown_self rc=350).
    if (reasons != kRmRebootReasonNone) return rm_error::kFailNoActionReboot;

    std::vector<RmRow*> targets;
    for (auto& row : primary->rows) {
        if (!row.live || (row.status & kRmStatusRunning) == 0) continue;
        if ((row.status & kRmStatusShutdownMasked) != 0) continue;  // shutdown_filtered alive=1
        targets.push_back(&row);
    }
    // RmShutdownOnlyRegistered: nothing is shut down unless every target can
    // be restarted (shutdown_onlyreg_alone rc=350, no message delivered).
    if (only_registered &&
        std::any_of(targets.begin(), targets.end(), [](const RmRow* row) { return !row->restartable; }))
        return rm_error::kFailNoActionReboot;
    advance(4);

    auto as_process = [](const RmRow& row) {
        RmProcess process;
        process.pid = row.pid;
        process.host_pid = row.host_pid;
        process.start_time = row.start_time;
        process.image_path = row.image_path;
        return process;
    };
    auto is_gui = [](const RmRow& row) {
        return row.type == kRmMainWindow || row.type == kRmOtherWindow || row.type == kRmExplorer;
    };

    // Phase 1: WM_QUERYENDSESSION(ENDSESSION_CLOSEAPP) to the GUI
    // applications. A refusal cancels a normal shutdown: every queried
    // application then gets WM_ENDSESSION(FALSE) and the call fails with
    // ERROR_FAIL_SHUTDOWN, statuses unchanged (shutdown_refuse rc=351,
    // childlog QES wp=0 lp=0x1 | ENDSESSION wp=0 lp=0x1). A forced shutdown
    // goes on regardless (shutdown_force2: QES then ENDSESSION wp=1).
    std::vector<RmRow*> queried;
    bool refused = false;
    for (RmRow* row : targets) {
        if (row->is_service || !is_gui(*row)) continue;
        const RmQueryResult answer = m_system.query_end_session(as_process(*row));
        if (answer == RmQueryResult::NoWindows) continue;
        queried.push_back(row);
        if (answer == RmQueryResult::Refused) refused = true;
    }
    if (refused && !force) {
        for (RmRow* row : queried) m_system.end_session(as_process(*row), false);
        return rm_error::kFailShutdown;
    }
    advance(8);
    if (primary->cancel.load()) return rm_error::kCancelled;

    // Phase 2: WM_ENDSESSION(TRUE), then WM_CLOSE to an application that is
    // still running (childlog ENDSESSION wp=1 | WM_CLOSE | WM_DESTROY).
    bool failed = false;
    for (RmRow* row : targets) {
        if (primary->cancel.load()) return rm_error::kCancelled;
        bool stopped = false;
        if (row->is_service) {
            stopped = m_system.stop_service(row->service_name);
        } else {
            const RmProcess process = as_process(*row);
            const bool was_queried = std::find(queried.begin(), queried.end(), row) != queried.end();
            if (was_queried) {
                m_system.end_session(process, true);
                stopped = m_system.wait_exit(process, m_settle_ms);
                if (!stopped) {
                    m_system.close_windows(process);
                    stopped = m_system.wait_exit(process, m_app_timeout_ms);
                }
            } else if (row->type == kRmConsole) {
                // Console applications get CTRL_CLOSE_EVENT
                // (shutdown_console childlog=ctrl 2).
                if (m_system.console_close(process))
                    stopped = m_system.wait_exit(process, m_app_timeout_ms);
            }
            // RmForceShutdown: an application that does not stop is
            // terminated (Learn RmShutdown, Guidelines for Applications).
            if (!stopped && force) stopped = m_system.terminate(process) &&
                                             m_system.wait_exit(process, m_app_timeout_ms);
        }
        if (stopped) {
            row->status = (row->status & kMaskBits) | kRmStatusStopped;
            row->live = row->is_service ? false : row->live;
        } else {
            row->status |= kRmStatusErrorOnStop;
            failed = true;
        }
    }
    advance(12);
    return failed ? rm_error::kFailShutdown : rm_error::kSuccess;
}

u32 RestartManager::restart(u32 handle, const Progress& progress) {
    const auto entry = lookup(handle);
    if (!entry) return rm_error::kInvalidHandle;                       // restart_invalid
    if (!entry->primary) return rm_error::kSessionCredentialConflict;  // join_restart
    const auto primary = primary_state(entry->key);
    if (!primary) return rm_error::kInvalidHandle;
    u32 rc = rm_error::kSuccess;
    if (!update_record(entry->key, [](RmSessionRecord& record) -> u32 {
            // Before any RmShutdown (restart_before_shutdown rc=776); again
            // after a restart it succeeds (restart_again rc=0).
            if (record.state == kStateRegistering) return rm_error::kRequestOutOfSequence;
            record.state = kStateRestarted;
            return rm_error::kSuccess;
        }, rc)) {
        return rm_error::kInvalidHandle;
    }
    if (rc != rm_error::kSuccess) return rc;
    if (progress) progress(percent(1, 4));
    bool failed = false;
    for (auto& row : primary->rows) {
        if ((row.status & kRmStatusStopped) == 0 || (row.status & kRmStatusRestartMasked) != 0 ||
            !row.restartable)
            continue;  // after_restart_gui: an unregistered app stays Stopped
        bool restarted = false;
        if (row.is_service) {
            restarted = m_system.start_service(row.service_name);
        } else {
            // RegisterApplicationRestart is the only source of a restart
            // command line, and Vitreo's refuses (E_FAIL), so no application
            // row is restartable; reaching here is a defect.
            static std::once_flag logged;
            std::call_once(logged, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED rstrtmgr!RmRestart: application restart\n");
            });
        }
        if (restarted) {
            row.status = (row.status & ~kRmStatusStopped) | kRmStatusRestarted;
        } else {
            row.status |= kRmStatusErrorOnRestart;
            failed = true;
        }
    }
    if (progress)
        for (u32 step = 2; step <= 4; ++step) progress(percent(step, 4));
    return failed ? rm_error::kFailRestart : rm_error::kSuccess;
}

u32 RestartManager::cancel(u32 handle) {
    const auto entry = lookup(handle);
    if (!entry) return rm_error::kInvalidHandle;  // cancel_invalid
    // Any session handle may cancel (join_cancel rc=0, cancel_idle rc=0).
    if (const auto primary = primary_state(entry->key)) primary->cancel.store(true);
    return rm_error::kSuccess;
}

// ---------------------------------------------------------------------------
// Filters
// ---------------------------------------------------------------------------

namespace {

bool same_target(const RmFilter& a, const RmFilter& b) {
    if (a.trigger != b.trigger) return false;
    if (a.trigger == kRmFilterTriggerFile) return rm_same_path(a.text, b.text);
    if (a.trigger == kRmFilterTriggerService) return iequals(a.text, b.text);
    return a.pid == b.pid && a.start_time == b.start_time;
}

}  // namespace

u32 RestartManager::add_filter(u32 handle, const RmFilter& filter) {
    const auto entry = lookup(handle);
    if (!entry) return rm_error::kInvalidHandle;  // addfilter_invalid
    if (!entry->primary) return rm_error::kSessionCredentialConflict;  // join_addfilter
    if (filter.trigger == kRmFilterTriggerInvalid) return rm_error::kBadArguments;  // none / two
    if (filter.action != kRmNoRestart && filter.action != kRmNoShutdown)
        return rm_error::kBadArguments;  // addfilter_action0 / action3
    const auto primary = primary_state(entry->key);
    if (!primary) return rm_error::kInvalidHandle;
    // The latest call for a target replaces its action in place and keeps
    // the first spelling (filters_override: 'c:\X\A.EXE' updated entry 0).
    for (auto& known : primary->filters) {
        if (same_target(known, filter)) {
            known.action = filter.action;
            return rm_error::kSuccess;
        }
    }
    primary->filters.push_back(filter);
    return rm_error::kSuccess;
}

u32 RestartManager::remove_filter(u32 handle, const RmFilter& filter) {
    const auto entry = lookup(handle);
    if (!entry) return rm_error::kInvalidHandle;  // removefilter_invalid
    if (!entry->primary) return rm_error::kSessionCredentialConflict;
    if (filter.trigger == kRmFilterTriggerInvalid) return rm_error::kBadArguments;
    const auto primary = primary_state(entry->key);
    if (!primary) return rm_error::kInvalidHandle;
    const auto it = std::find_if(primary->filters.begin(), primary->filters.end(),
                                 [&](const RmFilter& known) { return same_target(known, filter); });
    if (it == primary->filters.end()) return rm_error::kFileNotFound;  // removefilter_missing rc=2
    primary->filters.erase(it);
    return rm_error::kSuccess;
}

u32 RestartManager::filters(u32 handle, std::vector<RmFilter>& out) {
    const auto entry = lookup(handle);
    if (!entry) return rm_error::kInvalidHandle;
    if (!entry->primary) return rm_error::kSessionCredentialConflict;  // join_getfilterlist
    const auto primary = primary_state(entry->key);
    if (!primary) return rm_error::kInvalidHandle;
    out = primary->filters;
    return rm_error::kSuccess;
}

// ---------------------------------------------------------------------------
// Guest ABI
// ---------------------------------------------------------------------------

namespace {

/// RM_PROCESS_INFO: identical on x86 and x64 (sizeof 668 on both,
/// rstrtmgr_probe ptr_size rows).
constexpr u32 kProcessInfoSize = 668;
constexpr u32 kAppNameOffset = 12;
constexpr u32 kServiceNameOffset = kAppNameOffset + (kCchRmMaxAppName + 1) * 2;          // 524
constexpr u32 kAppTypeOffset = kServiceNameOffset + (kCchRmMaxSvcName + 1) * 2;          // 652
static_assert(kAppTypeOffset + 16 == kProcessInfoSize);

bool write_fixed_wide(GuestMemory& memory, GuestAddr at, const std::string& text, u32 capacity) {
    std::vector<u16> wide = utf8_to_utf16(text);
    if (!wide.empty() && wide.back() == 0) wide.pop_back();
    if (wide.size() > capacity - 1) wide.resize(capacity - 1);
    wide.resize(capacity, 0);
    return memory.write_bytes(at, reinterpret_cast<const Byte*>(wide.data()), wide.size() * sizeof(u16)).is_ok();
}

std::optional<std::string> read_wide(Marshaler& m, GuestAddr ptr) {
    if (ptr == 0) return std::nullopt;
    auto text = m.read_wide_string(ptr, 32768);
    if (text.is_err()) return std::nullopt;
    return text.value();
}

}  // namespace

void RestartManager::RmStartSession(Marshaler& m) {
    const GuestAddr handle_ptr = m.arg_ptr(0);
    // dwSessionFlags is reserved and ignored (start_flags1 rc=0).
    const GuestAddr key_ptr = m.arg_ptr(2);
    if (handle_ptr == 0 || key_ptr == 0) {  // start_null_handle / start_null_key rc=160, untouched
        m.set_return(rm_error::kBadArguments);
        return;
    }
    u32 handle = 0;
    std::string key;
    const u32 rc = start_session(handle, key);
    if (rc == rm_error::kSuccess &&
        (m.write_u32(handle_ptr, handle).is_err() || m.write_wide_string(key_ptr, key).is_err())) {
        (void)end_session(handle);
        m.set_return(rm_error::kBadArguments);
        return;
    }
    VITREO_TRACE("[rstrtmgr] RmStartSession -> %u handle=%u\n", rc, handle);
    m.set_return(rc);
}

void RestartManager::RmJoinSession(Marshaler& m) {
    const GuestAddr handle_ptr = m.arg_ptr(0);
    const GuestAddr key_ptr = m.arg_ptr(1);
    if (handle_ptr == 0 || key_ptr == 0) {  // join_null_handle / join_null_key
        m.set_return(rm_error::kBadArguments);
        return;
    }
    auto key = m.read_wide_string(key_ptr, kCchRmSessionKey + 1);
    u32 handle = 0;
    const u32 rc = join_session(handle, key.is_ok() ? key.value() : std::string());
    (void)m.write_u32(handle_ptr, handle);
    m.set_return(rc);
}

void RestartManager::RmEndSession(Marshaler& m) {
    m.set_return(end_session(static_cast<u32>(m.arg(0))));
}

void RestartManager::RmRegisterResources(Marshaler& m) {
    const u32 handle = static_cast<u32>(m.arg(0));
    const u32 file_count = static_cast<u32>(m.arg(1));
    const GuestAddr file_array = m.arg_ptr(2);
    const u32 app_count = static_cast<u32>(m.arg(3));
    const GuestAddr app_array = m.arg_ptr(4);
    const u32 service_count = static_cast<u32>(m.arg(5));
    const GuestAddr service_array = m.arg_ptr(6);
    if (!lookup(handle)) {  // reg_invalid rc=6
        m.set_return(rm_error::kInvalidHandle);
        return;
    }
    // A count with a NULL array is a bad argument (reg_files_null /
    // reg_apps_null / reg_svcs_null rc=160); a NULL entry is skipped
    // (reg_file_entry_null rc=0).
    if ((file_count != 0 && file_array == 0) || (app_count != 0 && app_array == 0) ||
        (service_count != 0 && service_array == 0)) {
        m.set_return(rm_error::kBadArguments);
        return;
    }
    const u32 pointer = m.cpu_is_64bit() ? 8u : 4u;
    auto read_strings = [&](GuestAddr array, u32 count, std::vector<std::string>& out) {
        for (u32 i = 0; i < count; ++i) {
            auto entry = m.read_ptr(array + static_cast<GuestAddr>(i) * pointer);
            if (entry.is_err()) return false;
            if (entry.value() == 0) continue;
            auto text = read_wide(m, static_cast<GuestAddr>(entry.value()));
            if (!text) return false;
            out.push_back(*text);
        }
        return true;
    };
    std::vector<std::string> files, services;
    std::vector<std::pair<u32, u64>> apps;
    bool ok = read_strings(file_array, file_count, files) &&
              read_strings(service_array, service_count, services);
    for (u32 i = 0; ok && i < app_count; ++i) {
        // RM_UNIQUE_PROCESS: DWORD pid + FILETIME, 12 bytes on both ABIs.
        const GuestAddr at = app_array + static_cast<GuestAddr>(i) * 12u;
        auto pid = m.read_u32(at);
        auto low = m.read_u32(at + 4);
        auto high = m.read_u32(at + 8);
        if (pid.is_err() || low.is_err() || high.is_err()) {
            ok = false;
            break;
        }
        apps.emplace_back(pid.value(), (static_cast<u64>(high.value()) << 32) | low.value());
    }
    if (!ok) {
        m.set_return(rm_error::kBadArguments);
        return;
    }
    const u32 rc = register_resources(handle, files, apps, services);
    VITREO_TRACE("[rstrtmgr] RmRegisterResources(%u, files=%u apps=%u svcs=%u) -> %u\n", handle,
                 file_count, app_count, service_count, rc);
    m.set_return(rc);
}

void RestartManager::RmGetList(Marshaler& m) {
    const u32 handle = static_cast<u32>(m.arg(0));
    const GuestAddr needed_ptr = m.arg_ptr(1);
    const GuestAddr count_ptr = m.arg_ptr(2);
    const GuestAddr array = m.arg_ptr(3);
    const GuestAddr reasons_ptr = m.arg_ptr(4);
    if (!lookup(handle)) {  // getlist_invalid rc=6, outputs untouched
        m.set_return(rm_error::kInvalidHandle);
        return;
    }
    if (needed_ptr == 0 || count_ptr == 0 || reasons_ptr == 0) {  // getlist_null_* rc=160
        m.set_return(rm_error::kBadArguments);
        return;
    }
    auto count = m.read_u32(count_ptr);
    if (count.is_err() || (array == 0 && count.value() != 0)) {  // getlist_null_array rc=160
        m.set_return(rm_error::kBadArguments);
        return;
    }
    std::vector<RmRow> rows;
    u32 reasons = 0;
    const u32 rc = get_list(handle, rows, reasons);
    if (rc != rm_error::kSuccess) {  // list_dir rc=5 / join_getlist rc=1219: untouched
        m.set_return(rc);
        return;
    }
    const u32 needed = static_cast<u32>(rows.size());
    (void)m.write_u32(needed_ptr, needed);
    (void)m.write_u32(reasons_ptr, reasons);
    if (needed > count.value()) {  // getlist_zero / getlist_more rc=234
        m.set_return(rm_error::kMoreData);
        return;
    }
    GuestMemory& memory = m.memory();
    for (u32 i = 0; i < needed; ++i) {
        const RmRow& row = rows[i];
        const GuestAddr at = array + static_cast<GuestAddr>(i) * kProcessInfoSize;
        bool ok = m.write_u32(at, row.pid).is_ok() &&
                  m.write_u32(at + 4, static_cast<u32>(row.start_time)).is_ok() &&
                  m.write_u32(at + 8, static_cast<u32>(row.start_time >> 32)).is_ok() &&
                  write_fixed_wide(memory, at + kAppNameOffset, row.app_name, kCchRmMaxAppName + 1) &&
                  write_fixed_wide(memory, at + kServiceNameOffset, row.service_name, kCchRmMaxSvcName + 1) &&
                  m.write_u32(at + kAppTypeOffset, row.type).is_ok() &&
                  m.write_u32(at + kAppTypeOffset + 4, row.status).is_ok() &&
                  m.write_u32(at + kAppTypeOffset + 8, row.session_id).is_ok() &&
                  m.write_u32(at + kAppTypeOffset + 12, row.restartable ? 1u : 0u).is_ok();
        if (!ok) {
            m.set_return(rm_error::kBadArguments);
            return;
        }
    }
    (void)m.write_u32(count_ptr, needed);
    VITREO_TRACE("[rstrtmgr] RmGetList(%u) -> %u apps reasons=0x%x\n", handle, needed, reasons);
    m.set_return(rm_error::kSuccess);
}

RestartManager::Progress RestartManager::guest_progress(Marshaler& m, GuestAddr callback) {
    if (callback == 0 || !m_guest_call) return {};
    const bool is64 = m.cpu_is_64bit();
    // RM_WRITE_STATUS_CALLBACK takes one UINT; x86 rstrtmgr.dll calls it
    // __stdcall (a __cdecl callback corrupted the caller's frame on winoracle).
    return [this, callback, is64](u32 pct) {
        const u64 args[1] = {pct};
        (void)m_guest_call(callback, args, 1, is64);
    };
}

void RestartManager::RmShutdown(Marshaler& m) {
    const u32 handle = static_cast<u32>(m.arg(0));
    const u32 flags = static_cast<u32>(m.arg(1));
    const u32 rc = shutdown(handle, flags, guest_progress(m, m.arg_ptr(2)));
    VITREO_TRACE("[rstrtmgr] RmShutdown(%u, 0x%x) -> %u\n", handle, flags, rc);
    m.set_return(rc);
}

void RestartManager::RmRestart(Marshaler& m) {
    const u32 handle = static_cast<u32>(m.arg(0));
    // dwRestartFlags is reserved and ignored (restart_flags1 rc=0).
    const u32 rc = restart(handle, guest_progress(m, m.arg_ptr(2)));
    VITREO_TRACE("[rstrtmgr] RmRestart(%u) -> %u\n", handle, rc);
    m.set_return(rc);
}

void RestartManager::RmCancelCurrentTask(Marshaler& m) {
    m.set_return(cancel(static_cast<u32>(m.arg(0))));
}

namespace {

/// The one target an RmAddFilter / RmRemoveFilter call names; trigger
/// Invalid when none or more than one is given (addfilter_none / _two).
std::optional<RmFilter> read_filter_target(Marshaler& m, GuestAddr module, GuestAddr process,
                                           GuestAddr service) {
    RmFilter filter;
    const int given = (module != 0) + (process != 0) + (service != 0);
    if (given != 1) return filter;
    if (module != 0) {
        auto text = read_wide(m, module);
        if (!text) return std::nullopt;
        filter.trigger = kRmFilterTriggerFile;
        filter.text = *text;
    } else if (service != 0) {
        auto text = read_wide(m, service);
        if (!text) return std::nullopt;
        filter.trigger = kRmFilterTriggerService;
        filter.text = *text;
    } else {
        auto pid = m.read_u32(process);
        auto low = m.read_u32(process + 4);
        auto high = m.read_u32(process + 8);
        if (pid.is_err() || low.is_err() || high.is_err()) return std::nullopt;
        filter.trigger = kRmFilterTriggerProcess;
        filter.pid = pid.value();
        filter.start_time = (static_cast<u64>(high.value()) << 32) | low.value();
    }
    return filter;
}

}  // namespace

void RestartManager::RmAddFilter(Marshaler& m) {
    const u32 handle = static_cast<u32>(m.arg(0));
    if (!lookup(handle)) {
        m.set_return(rm_error::kInvalidHandle);
        return;
    }
    auto filter = read_filter_target(m, m.arg_ptr(1), m.arg_ptr(2), m.arg_ptr(3));
    if (!filter) {
        m.set_return(rm_error::kBadArguments);
        return;
    }
    filter->action = static_cast<u32>(m.arg(4));
    m.set_return(add_filter(handle, *filter));
}

void RestartManager::RmRemoveFilter(Marshaler& m) {
    const u32 handle = static_cast<u32>(m.arg(0));
    if (!lookup(handle)) {
        m.set_return(rm_error::kInvalidHandle);
        return;
    }
    auto filter = read_filter_target(m, m.arg_ptr(1), m.arg_ptr(2), m.arg_ptr(3));
    if (!filter) {
        m.set_return(rm_error::kBadArguments);
        return;
    }
    m.set_return(remove_filter(handle, *filter));
}

void RestartManager::RmGetFilterList(Marshaler& m) {
    const u32 handle = static_cast<u32>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const u32 capacity = static_cast<u32>(m.arg(2));
    const GuestAddr needed_ptr = m.arg_ptr(3);
    if (!lookup(handle)) {  // getfilterlist_invalid rc=6, needed untouched
        m.set_return(rm_error::kInvalidHandle);
        return;
    }
    if (needed_ptr == 0) {  // getfilterlist_null_needed / _buf_null_needed rc=160
        m.set_return(rm_error::kBadArguments);
        return;
    }
    std::vector<RmFilter> list;
    const u32 rc = filters(handle, list);
    if (rc != rm_error::kSuccess) {
        m.set_return(rc);
        return;
    }
    // RM_FILTER_INFO: FilterAction, FilterTrigger, cbNextOffset, then the
    // union (LPWSTR or RM_UNIQUE_PROCESS) at pointer alignment: 32 bytes on
    // x64 (union at 16), 24 on x86 (union at 12). A string entry's text
    // follows its header; each entry is padded to 8 bytes and the padding is
    // left as it was (filters_three bytes=...cccc).
    const bool is64 = m.cpu_is_64bit();
    const u32 header = is64 ? 32u : 24u;
    const u32 union_offset = is64 ? 16u : 12u;
    std::vector<u32> sizes;
    std::vector<std::vector<u16>> texts;
    u32 total = 0;
    for (const auto& filter : list) {
        std::vector<u16> text;
        u32 size = header;
        if (filter.trigger != kRmFilterTriggerProcess) {
            text = utf8_to_utf16(filter.text);
            if (text.empty() || text.back() != 0) text.push_back(0);
            size += static_cast<u32>(text.size() * sizeof(u16));
        }
        size = (size + 7u) & ~7u;
        sizes.push_back(size);
        texts.push_back(std::move(text));
        total += size;
    }
    (void)m.write_u32(needed_ptr, total);
    if (total == 0) {  // filters_empty size rc=0 needed=0
        m.set_return(rm_error::kSuccess);
        return;
    }
    if (buffer == 0 || capacity < total) {  // filters_three short rc=234 untouched=1
        m.set_return(rm_error::kMoreData);
        return;
    }
    GuestAddr at = buffer;
    for (usize i = 0; i < list.size(); ++i) {
        const RmFilter& filter = list[i];
        const bool last = i + 1 == list.size();
        std::vector<u8> head(header, 0);
        auto put32 = [&](u32 offset, u32 value) { std::memcpy(head.data() + offset, &value, 4); };
        put32(0, filter.action);
        put32(4, filter.trigger);
        put32(8, last ? 0u : sizes[i]);
        if (filter.trigger == kRmFilterTriggerProcess) {
            put32(union_offset, filter.pid);
            put32(union_offset + 4, static_cast<u32>(filter.start_time));
            put32(union_offset + 8, static_cast<u32>(filter.start_time >> 32));
        } else {
            const u64 text_at = at + header;
            std::memcpy(head.data() + union_offset, &text_at, is64 ? 8 : 4);
        }
        bool ok = m.memory().write_bytes(at, head.data(), head.size()).is_ok();
        if (ok && !texts[i].empty())
            ok = m.memory().write_bytes(at + header, reinterpret_cast<const Byte*>(texts[i].data()),
                                       texts[i].size() * sizeof(u16)).is_ok();
        if (!ok) {
            m.set_return(rm_error::kBadArguments);
            return;
        }
        at += sizes[i];
    }
    m.set_return(rm_error::kSuccess);
}

void RestartManager::RmReserveHeap(Marshaler& m) {
    // Exported by rstrtmgr.dll but documented nowhere (one stack argument on
    // x86); fail loudly rather than guess its contract.
    (void)m.arg(0);
    static std::once_flag logged;
    std::call_once(logged, [] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED rstrtmgr!RmReserveHeap: undocumented export\n");
    });
    m.set_return(rm_error::kCallNotImplemented);
}

DllExports create_rstrtmgr_thunks(RestartManager& manager) {
    using Method = void (RestartManager::*)(Marshaler&);
    struct Binding {
        const char* name;
        Method method;
    };
    static constexpr Binding kBindings[] = {
        {"RmAddFilter", &RestartManager::RmAddFilter},
        {"RmCancelCurrentTask", &RestartManager::RmCancelCurrentTask},
        {"RmEndSession", &RestartManager::RmEndSession},
        {"RmGetFilterList", &RestartManager::RmGetFilterList},
        {"RmGetList", &RestartManager::RmGetList},
        {"RmJoinSession", &RestartManager::RmJoinSession},
        {"RmRegisterResources", &RestartManager::RmRegisterResources},
        {"RmRemoveFilter", &RestartManager::RmRemoveFilter},
        {"RmReserveHeap", &RestartManager::RmReserveHeap},
        {"RmRestart", &RestartManager::RmRestart},
        {"RmShutdown", &RestartManager::RmShutdown},
        {"RmStartSession", &RestartManager::RmStartSession},
    };
    DllExports exports;
    for (const auto& contract : kRmExports) {
        Method method = nullptr;
        for (const auto& binding : kBindings)
            if (std::strcmp(binding.name, contract.name) == 0) method = binding.method;
        if (method == nullptr) continue;
        exports.entries.push_back({contract.name, contract.ordinal,
                                   [&manager, method](Marshaler& m) { (manager.*method)(m); },
                                   static_cast<u16>(contract.arguments * 4)});
    }
    return exports;
}

}  // namespace vitreo::winapi::rstrtmgr
