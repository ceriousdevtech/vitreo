// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file rstrtmgr.hpp
/// @brief Restart Manager (rstrtmgr.dll) over Vitreo's process model.
///
/// Contract: Microsoft Learn restartmanager.h reference (RmStartSession ...
/// RmGetFilterList), "Guidelines for Applications" (WM_QUERYENDSESSION /
/// WM_ENDSESSION / WM_CLOSE with ENDSESSION_CLOSEAPP, console notification),
/// RestartManager.h of SDK 10.0.26100 (tests/oracle_data excerpt) and the
/// winoracle measurements in tools/oracle_probe/rstrtmgr_probe{32,64}.expected.
///
/// A session is capsule-wide: its registrations live in a file under the
/// capsule's runtime directory, so a secondary installer in another guest
/// process joins it with the session key (RmJoinSession). The primary
/// installer's process alone keeps the affected-application list, the
/// filters and the shutdown/restart state, as only the primary may call
/// RmGetList, RmShutdown, RmRestart and the filter functions (a secondary
/// gets ERROR_SESSION_CREDENTIAL_CONFLICT; measured).

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::capsule { class Vfs; }

namespace vitreo::winapi::inline rstrtmgr {

struct RmExportContract {
    const char* name;
    u16 ordinal;
    u16 arguments;
};
#include "winapi/system/rstrtmgr/rstrtmgr_contract.inc"

/// Win32 error codes the Restart Manager returns (Learn return-value tables).
namespace rm_error {
inline constexpr u32 kSuccess = 0;
inline constexpr u32 kFileNotFound = 2;          // RmRemoveFilter: no such filter (measured)
inline constexpr u32 kAccessDenied = 5;          // RmGetList: a registered path is a directory
inline constexpr u32 kInvalidHandle = 6;
inline constexpr u32 kOutOfMemory = 14;
inline constexpr u32 kWriteFault = 29;
inline constexpr u32 kCallNotImplemented = 120;
inline constexpr u32 kBadArguments = 160;
inline constexpr u32 kMoreData = 234;
inline constexpr u32 kFailNoActionReboot = 350;
inline constexpr u32 kFailShutdown = 351;
inline constexpr u32 kFailRestart = 352;
inline constexpr u32 kMaxSessionsReached = 353;
inline constexpr u32 kRequestOutOfSequence = 776;
inline constexpr u32 kSessionCredentialConflict = 1219;
inline constexpr u32 kCancelled = 1223;
}  // namespace rm_error

/// "A maximum of 64 Restart Manager sessions per user session can be open
/// on the system at the same time" (Learn RmStartSession; 64 measured).
inline constexpr usize kRmMaxSessions = 64;

/// A guest process as the Restart Manager sees it.
struct RmProcess {
    u32 pid{0};               ///< Windows process ID
    u32 host_pid{0};          ///< macOS pid hosting it (liveness, IPC)
    u64 start_time{0};        ///< creation FILETIME (GetProcessTimes)
    std::string image_path;   ///< Windows path of the image (UTF-8)
};

/// What a row needs to know about a running application.
struct RmAppFacts {
    std::string name;          ///< FileDescription, else the image file name
    u32 type{kRmUnknownApp};   ///< kRmMainWindow / kRmOtherWindow / kRmConsole / kRmExplorer
    u32 session_id{1};         ///< ProcessIdToSessionId
    bool restartable{false};   ///< registered with RegisterApplicationRestart
};

struct RmServiceFacts {
    bool exists{false};
    bool running{false};
    u32 pid{0};
    u64 start_time{0};
    std::string display_name;
};

enum class RmPathKind { Missing, File, Directory };

/// Outcome of asking an application's top-level windows WM_QUERYENDSESSION.
enum class RmQueryResult { Accepted, Refused, NoWindows };

/// The system the Restart Manager works over. The runtime implements it
/// with the capsule's process registry, VFS, window registry, cross-process
/// messaging and SCM (rstrtmgr_host.cpp); tests substitute a model.
class RmSystem {
public:
    virtual ~RmSystem() = default;
    [[nodiscard]] virtual u32 current_pid() = 0;
    [[nodiscard]] virtual std::vector<RmProcess> processes() = 0;
    [[nodiscard]] virtual RmPathKind classify_path(const std::string& path) = 0;
    /// Processes among @p candidates that use @p path: its image, a loaded
    /// module, an open handle or a mapping. Returns their pids.
    [[nodiscard]] virtual std::vector<u32> processes_using(
        const std::string& path, const std::vector<RmProcess>& candidates) = 0;
    [[nodiscard]] virtual RmAppFacts app_facts(const RmProcess& process) = 0;
    [[nodiscard]] virtual RmServiceFacts service(const std::string& name) = 0;
    /// Running services whose process is @p pid (short names).
    [[nodiscard]] virtual std::vector<std::string> services_in_process(u32 pid) = 0;
    [[nodiscard]] virtual bool process_alive(const RmProcess& process) = 0;
    /// WM_QUERYENDSESSION(0, ENDSESSION_CLOSEAPP) to every top-level window.
    [[nodiscard]] virtual RmQueryResult query_end_session(const RmProcess& process) = 0;
    /// WM_ENDSESSION(@p ending, ENDSESSION_CLOSEAPP) to every top-level window.
    virtual void end_session(const RmProcess& process, bool ending) = 0;
    /// WM_CLOSE to every top-level window.
    virtual void close_windows(const RmProcess& process) = 0;
    /// Console shutdown notification (CTRL_CLOSE_EVENT measured). False when
    /// it could not be delivered.
    [[nodiscard]] virtual bool console_close(const RmProcess& process) = 0;
    /// Wait up to @p timeout_ms for the process to exit; true when it did.
    [[nodiscard]] virtual bool wait_exit(const RmProcess& process, u32 timeout_ms) = 0;
    [[nodiscard]] virtual bool terminate(const RmProcess& process) = 0;
    [[nodiscard]] virtual bool stop_service(const std::string& name) = 0;
    [[nodiscard]] virtual bool start_service(const std::string& name) = 0;
};

/// One RM_PROCESS_INFO row.
struct RmRow {
    u32 pid{0};
    u64 start_time{0};
    std::string app_name;
    std::string service_name;
    u32 type{kRmUnknownApp};
    u32 status{kRmStatusUnknown};
    u32 session_id{0};
    bool restartable{false};
    // Bookkeeping, not part of the structure.
    bool is_service{false};
    bool live{false};
    bool self{false};
    u32 host_pid{0};
    std::string image_path;
};

struct RmFilter {
    u32 trigger{kRmFilterTriggerInvalid};
    u32 action{kRmInvalidFilterAction};
    std::string text;         ///< file path or service short name (UTF-8)
    u32 pid{0};
    u64 start_time{0};
};

/// Shared session record (capsule-wide, file backed).
struct RmSessionRecord {
    u32 owner_host_pid{0};
    u32 state{0};  ///< 0 registering, 1 RmShutdown called, 2 RmRestart called
    std::vector<std::string> files;
    std::vector<std::pair<u32, u64>> apps;
    std::vector<std::string> services;
};

class RestartManager {
public:
    using GuestCall = std::function<u64(GuestAddr, const u64*, usize, bool)>;

    /// @p store_dir holds one file per live session (capsule-wide).
    RestartManager(RmSystem& system, std::string store_dir);

    void set_guest_call(GuestCall call) { m_guest_call = std::move(call); }
    /// Timeouts for an application / service to stop (Learn RmShutdown:
    /// 30 s and 20 s for forced shutdown).
    void set_timeouts(u32 app_ms, u32 service_ms, u32 settle_ms) {
        m_app_timeout_ms = app_ms;
        m_service_timeout_ms = service_ms;
        m_settle_ms = settle_ms;
    }

    // Host-level operations (the thunks marshal around these).
    [[nodiscard]] u32 start_session(u32& handle, std::string& key);
    [[nodiscard]] u32 join_session(u32& handle, const std::string& key);
    [[nodiscard]] u32 end_session(u32 handle);
    [[nodiscard]] u32 register_resources(u32 handle, const std::vector<std::string>& files,
                                         const std::vector<std::pair<u32, u64>>& apps,
                                         const std::vector<std::string>& services);
    [[nodiscard]] u32 get_list(u32 handle, std::vector<RmRow>& rows, u32& reasons);
    using Progress = std::function<void(u32)>;
    [[nodiscard]] u32 shutdown(u32 handle, u32 flags, const Progress& progress);
    [[nodiscard]] u32 restart(u32 handle, const Progress& progress);
    [[nodiscard]] u32 cancel(u32 handle);
    [[nodiscard]] u32 add_filter(u32 handle, const RmFilter& filter);
    [[nodiscard]] u32 remove_filter(u32 handle, const RmFilter& filter);
    [[nodiscard]] u32 filters(u32 handle, std::vector<RmFilter>& out);

    // Guest-ABI entry points.
    void RmStartSession(Marshaler& m);
    void RmJoinSession(Marshaler& m);
    void RmEndSession(Marshaler& m);
    void RmRegisterResources(Marshaler& m);
    void RmGetList(Marshaler& m);
    void RmShutdown(Marshaler& m);
    void RmRestart(Marshaler& m);
    void RmCancelCurrentTask(Marshaler& m);
    void RmAddFilter(Marshaler& m);
    void RmRemoveFilter(Marshaler& m);
    void RmGetFilterList(Marshaler& m);
    void RmReserveHeap(Marshaler& m);

private:
    struct Primary {
        std::vector<RmRow> rows;
        std::vector<RmFilter> filters;
        std::atomic<bool> cancel{false};
    };
    struct HandleEntry {
        std::string key;
        bool primary{false};
    };

    [[nodiscard]] std::optional<HandleEntry> lookup(u32 handle);
    [[nodiscard]] u32 refresh(const std::string& key, Primary& primary, u32& reasons);
    [[nodiscard]] u32 filter_status(const RmRow& row, const std::vector<RmFilter>& filters) const;
    [[nodiscard]] std::shared_ptr<Primary> primary_state(const std::string& key);
    [[nodiscard]] Progress guest_progress(Marshaler& m, GuestAddr callback);

    // Store.
    [[nodiscard]] std::string record_path(const std::string& key) const;
    [[nodiscard]] usize live_sessions();
    [[nodiscard]] bool read_record(const std::string& key, RmSessionRecord& record);
    /// Read-modify-write under the record's file lock. False when missing.
    [[nodiscard]] bool update_record(const std::string& key,
                                     const std::function<u32(RmSessionRecord&)>& edit,
                                     u32& result);
    [[nodiscard]] bool create_record(const std::string& key);
    void remove_record(const std::string& key);

    RmSystem& m_system;
    std::string m_store_dir;
    GuestCall m_guest_call;
    u32 m_app_timeout_ms{30000};
    u32 m_service_timeout_ms{20000};
    u32 m_settle_ms{1000};
    std::mutex m_mutex;
    u32 m_next_handle{0};
    std::map<u32, HandleEntry> m_handles;
    std::map<std::string, std::shared_ptr<Primary>> m_primaries;
};

/// Case-insensitive, separator-insensitive Windows path equality.
[[nodiscard]] bool rm_same_path(const std::string& a, const std::string& b);

/// The host-backed RmSystem (capsule processes, VFS, window registry, SCM).
struct RmHostServices {
    capsule::Vfs* vfs{nullptr};
    ScmManager* scm{nullptr};
    ModuleManager* modules{nullptr};
    std::string capsule_root;
};
[[nodiscard]] std::unique_ptr<RmSystem> make_host_rm_system(const RmHostServices& services);

/// rstrtmgr.dll exports bound to @p manager (which must outlive them).
[[nodiscard]] DllExports create_rstrtmgr_thunks(RestartManager& manager);

}  // namespace vitreo::winapi::rstrtmgr
