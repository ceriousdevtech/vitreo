// SPDX-License-Identifier: LGPL-2.1-only

/// @file rstrtmgr_host.cpp
/// @brief The Restart Manager's view of the capsule: guest processes from
///        the process registry, file use from the loader (this process and,
///        over IPC, its peers) and the host's open-file table, application
///        facts from the image (subsystem, VS_VERSION_INFO FileDescription)
///        and the window registry, shutdown messages over cross-process
///        SendMessage/PostMessage, services through the SCM.

#include "winapi/system/rstrtmgr/rstrtmgr.hpp"

#include "capsule/vfs/vfs.hpp"
#include "core/pe/parser/pe_parser.hpp"
#include "core/pe/parser/version_info.hpp"
#include "ipc/hwnd_registry.hpp"
#include "ipc/process_handle.hpp"
#include "ipc/process_registry.hpp"
#include "winapi/advapi32/services/scm.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/loader/module_snapshot.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/version/version.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <libproc.h>
#include <mutex>
#include <signal.h>
#include <sys/proc.h>
#include <sys/proc_info.h>
#include <thread>

namespace vitreo::winapi::inline rstrtmgr {

namespace {

constexpr u32 WM_CLOSE = 0x0010;
constexpr u32 WM_QUERYENDSESSION = 0x0011;
constexpr u32 WM_ENDSESSION = 0x0016;
constexpr u64 ENDSESSION_CLOSEAPP = 0x00000001;
constexpr u32 SMTO_ABORTIFHUNG = 0x0002;
/// How long one window may take to answer a session message.
constexpr u32 kMessageTimeoutMs = 5000;

std::wstring widen(const std::string& utf8) {
    std::wstring out;
    for (u16 unit : utf8_to_utf16(utf8))
        if (unit != 0) out.push_back(static_cast<wchar_t>(unit));
    return out;
}

std::string narrow(const std::wstring& wide) {
    std::vector<u16> units;
    for (wchar_t ch : wide) units.push_back(static_cast<u16>(ch));
    return utf16_to_utf8(units.data(), static_cast<int>(units.size()));
}

bool absolute_windows_path(const std::string& path) {
    if (path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':' &&
        (path[2] == '\\' || path[2] == '/'))
        return true;
    return path.size() >= 2 && (path[0] == '\\' || path[0] == '/') && (path[1] == '\\' || path[1] == '/');
}

std::string file_name(const std::string& path) {
    const auto slash = path.find_last_of("\\/");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

bool host_alive(u32 host_pid) {
    if (host_pid == 0) return false;
    proc_bsdinfo info{};
    if (::proc_pidinfo(static_cast<int>(host_pid), PROC_PIDTBSDINFO, 0, &info, sizeof info) !=
        static_cast<int>(sizeof info))
        return ::kill(static_cast<pid_t>(host_pid), 0) == 0;
    return info.pbi_status != SZOMB;
}

class HostRmSystem final : public RmSystem {
public:
    explicit HostRmSystem(const RmHostServices& services) : m_services(services) {}

    u32 current_pid() override { return ipc::guest_process_id(); }

    std::vector<RmProcess> processes() override {
        std::vector<RmProcess> out;
        for (const auto& entry : ipc::list_processes(m_services.capsule_root)) {
            RmProcess process;
            process.pid = entry.pid;
            process.host_pid = entry.host_pid;
            process.image_path = entry.image_path;
            process.start_time = ipc::host_process_start_filetime(entry.host_pid).value_or(0);
            out.push_back(std::move(process));
        }
        return out;
    }

    RmPathKind classify_path(const std::string& path) override {
        // RmRegisterResources takes full paths; a relative one names nothing
        // (list_relative needed=0).
        if (m_services.vfs == nullptr || !absolute_windows_path(path)) return RmPathKind::Missing;
        auto info = m_services.vfs->stat(path);
        if (info.is_err()) return RmPathKind::Missing;
        return (static_cast<u32>(info.value().attributes) &
                static_cast<u32>(capsule::FileAttributes::Directory)) != 0
                   ? RmPathKind::Directory
                   : RmPathKind::File;
    }

    std::vector<u32> processes_using(const std::string& path,
                                     const std::vector<RmProcess>& candidates) override {
        std::vector<u32> users;
        // Open handles and mappings: every guest handle and mapping is a host
        // descriptor or mapping of the backing file, which the host's
        // per-process file table reports (list_child_open, list_self_open).
        std::vector<u32> host_users;
        if (m_services.vfs != nullptr) {
            auto host = m_services.vfs->resolve_host_path(path);
            if (host.is_ok()) {
                std::vector<int> pids(4096);
                const int bytes = ::proc_listpidspath(PROC_ALL_PIDS, 0, host.value().c_str(), 0,
                                                      pids.data(),
                                                      static_cast<int>(pids.size() * sizeof(int)));
                for (int i = 0; bytes > 0 && i < bytes / static_cast<int>(sizeof(int)); ++i)
                    host_users.push_back(static_cast<u32>(pids[static_cast<usize>(i)]));
            }
        }
        const u32 self = current_pid();
        for (const auto& process : candidates) {
            bool uses = rm_same_path(process.image_path, path);  // list_child_exe
            if (!uses && std::find(host_users.begin(), host_users.end(), process.host_pid) != host_users.end())
                uses = true;
            if (!uses) uses = module_loaded(process, self, path);  // list_child_dll
            if (uses) users.push_back(process.pid);
        }
        return users;
    }

    RmAppFacts app_facts(const RmProcess& process) override {
        RmAppFacts facts;
        facts.name = file_name(process.image_path);
        // Every Vitreo process runs in the interactive session that
        // ProcessIdToSessionId reports (1); RegisterApplicationRestart
        // refuses (E_FAIL), so no application is registered for restart.
        facts.session_id = 1;
        facts.restartable = false;
        std::vector<u8> image;
        if (m_services.vfs != nullptr) {
            auto host = m_services.vfs->resolve_host_path(process.image_path);
            if (host.is_ok()) {
                std::ifstream in(host.value(), std::ios::binary);
                image.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
        }
        pe::Subsystem subsystem = pe::Subsystem::Unknown;
        if (!image.empty()) {
            auto parsed = pe::parse_pe(std::span<const u8>(image));
            if (parsed.is_ok()) subsystem = parsed.value().subsystem;
            // strAppName: the FileDescription (list_charmap 'Character Map',
            // list_cmd 'Windows Command Processor'), else the image file name
            // (list_child_exe 'rmchild.exe').
            u32 error = 0;
            const auto resource = version_resource_from_image(image, error);
            if (!resource.empty()) {
                const auto strings = pe::parse_version_info_strings(resource);
                if (!strings.file_description.empty()) facts.name = strings.file_description;
            }
        }
        std::string windows = "C:\\Windows\\explorer.exe";
        if (rm_same_path(process.image_path, windows)) {
            facts.type = kRmExplorer;
        } else if (subsystem == pe::Subsystem::WindowsCui) {
            facts.type = kRmConsole;  // list_child_exe type=5 (console image with a window)
        } else if (subsystem == pe::Subsystem::WindowsGui) {
            // list_gui_subsystem type=1 (visible top-level window);
            // list_gui_hidden type=2 (none shown).
            facts.type = top_level_windows(process, true).empty() ? kRmOtherWindow : kRmMainWindow;
        }
        return facts;
    }

    RmServiceFacts service(const std::string& name) override {
        RmServiceFacts facts;
        if (m_services.scm == nullptr) return facts;
        const std::wstring wide = widen(name);
        if (!m_services.scm->service_exists(wide)) return facts;
        facts.exists = true;
        if (auto config = m_services.scm->query_config(wide)) facts.display_name = narrow(config->display_name);
        const ServiceStatus status = m_services.scm->query_status(wide);
        if (status.current_state != service_constants::SERVICE_STOPPED && status.process_id != 0 &&
            host_alive(status.process_id)) {
            facts.running = true;
            facts.pid = windows_pid(status.process_id);
            facts.start_time = ipc::host_process_start_filetime(status.process_id).value_or(0);
        }
        return facts;
    }

    std::vector<std::string> services_in_process(u32 pid) override {
        std::vector<std::string> names;
        if (m_services.scm == nullptr) return names;
        for (const auto& config : m_services.scm->enumerate_services()) {
            const ServiceStatus status = m_services.scm->query_status(config.name);
            if (status.current_state == service_constants::SERVICE_STOPPED || status.process_id == 0) continue;
            if (windows_pid(status.process_id) == pid) names.push_back(narrow(config.name));
        }
        return names;
    }

    bool process_alive(const RmProcess& process) override { return host_alive(process.host_pid); }

    RmQueryResult query_end_session(const RmProcess& process) override {
        const auto windows = top_level_windows(process, false);
        if (windows.empty()) return RmQueryResult::NoWindows;
        bool refused = false;
        for (u32 hwnd : windows) {
            u64 result = 1;
            if (send(process, hwnd, WM_QUERYENDSESSION, 0, ENDSESSION_CLOSEAPP, result) && result == 0)
                refused = true;
        }
        return refused ? RmQueryResult::Refused : RmQueryResult::Accepted;
    }

    void end_session(const RmProcess& process, bool ending) override {
        for (u32 hwnd : top_level_windows(process, false)) {
            u64 result = 0;
            (void)send(process, hwnd, WM_ENDSESSION, ending ? 1 : 0, ENDSESSION_CLOSEAPP, result);
        }
    }

    void close_windows(const RmProcess& process) override {
        for (u32 hwnd : top_level_windows(process, false))
            (void)ipc::remote_post_message(static_cast<pid_t>(process.host_pid), hwnd, WM_CLOSE, 0, 0);
    }

    bool console_close(const RmProcess& process) override {
        // CTRL_CLOSE_EVENT has to run the target's HandlerRoutines on a new
        // thread in that process; Vitreo has no cross-process console
        // control delivery yet, so the notification fails and only a forced
        // shutdown stops a console application.
        (void)process;
        static std::once_flag logged;
        std::call_once(logged, [] {
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED rstrtmgr!RmShutdown: CTRL_CLOSE_EVENT to a console application "
                         "in another process\n");
        });
        return false;
    }

    bool wait_exit(const RmProcess& process, u32 timeout_ms) override {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            if (!host_alive(process.host_pid)) return true;
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    bool terminate(const RmProcess& process) override {
        ipc::ProcessObject* object = ipc::track_process(static_cast<pid_t>(process.host_pid));
        return object != nullptr && ipc::terminate_process(*object, 1);
    }

    bool stop_service(const std::string& name) override {
        if (m_services.scm == nullptr) return false;
        ServiceStatus status;
        u32 error = 0;
        const std::wstring wide = widen(name);
        if (!m_services.scm->control_service(wide, service_constants::SERVICE_CONTROL_STOP, status, error))
            return false;
        // Learn RmShutdown: a service gets 20 seconds to stop.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (std::chrono::steady_clock::now() < deadline) {
            if (m_services.scm->query_status(wide).current_state == service_constants::SERVICE_STOPPED) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return false;
    }

    bool start_service(const std::string& name) override {
        if (m_services.scm == nullptr) return false;
        u32 error = 0;
        return m_services.scm->start_service(widen(name), {}, error);
    }

private:
    u32 windows_pid(u32 host_pid) {
        for (const auto& entry : ipc::list_processes(m_services.capsule_root))
            if (entry.host_pid == host_pid) return entry.pid;
        return 0;
    }

    bool module_loaded(const RmProcess& process, u32 self, const std::string& path) {
        if (process.pid == self) {
            if (m_services.modules == nullptr) return false;
            for (GuestAddr base : m_services.modules->get_all_module_handles()) {
                const ModuleInfo* info = m_services.modules->get_module_info_by_handle(base);
                if (info != nullptr && rm_same_path(info->path, path)) return true;
            }
            return false;
        }
        const auto snapshot = ipc::remote_module_snapshot(static_cast<pid_t>(process.host_pid));
        if (!snapshot) return false;
        return std::any_of(snapshot->modules.begin(), snapshot->modules.end(),
                           [&](const LoadedModuleSnapshot& module) { return rm_same_path(module.path, path); });
    }

    std::vector<u32> top_level_windows(const RmProcess& process, bool visible_only) {
        std::vector<u32> windows;
        for (const auto& entry : ipc::hwnd_registry_enumerate()) {
            if (entry.owner_host_pid != process.host_pid || entry.parent_hwnd != 0) continue;
            if (visible_only && !entry.visible) continue;
            windows.push_back(entry.hwnd);
        }
        return windows;
    }

    bool send(const RmProcess& process, u32 hwnd, u32 message, u64 wparam, u64 lparam, u64& result) {
        ipc::RemoteSendStatus status = ipc::RemoteSendStatus::Completed;
        std::vector<Byte> out;
        if (!ipc::remote_send_message(static_cast<pid_t>(process.host_pid), hwnd, message, wparam, lparam,
                                      SMTO_ABORTIFHUNG, kMessageTimeoutMs, {}, 0, status, result, out))
            return false;
        return status == ipc::RemoteSendStatus::Completed;
    }

    RmHostServices m_services;
};

}  // namespace

std::unique_ptr<RmSystem> make_host_rm_system(const RmHostServices& services) {
    return std::make_unique<HostRmSystem>(services);
}

}  // namespace vitreo::winapi::rstrtmgr
