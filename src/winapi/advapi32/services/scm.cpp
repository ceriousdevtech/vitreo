// SPDX-License-Identifier: LGPL-2.1-only
/// @file scm.cpp
/// @brief advapi32 Service Control Manager implementation. See scm.hpp.

#include "winapi/advapi32/services/scm_internal.hpp"

#include "winapi/advapi32/security/security.hpp"
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include <string>

namespace vitreo::winapi::inline advapi32 {

using namespace scm_detail;
using namespace service_constants;

// =============================================================================
// ScmManager
// =============================================================================

ScmManager::ScmManager(capsule::Registry& registry, capsule::Vfs& vfs)
    : m_registry(registry), m_vfs(vfs) {
    // A service process is told what it is through the environment, before any
    // guest code runs. This is what lets StartServiceCtrlDispatcher
    // reject a service binary that was launched directly.
    if (const char* name = std::getenv("VITREO_SERVICE_NAME");
        name != nullptr && name[0] != '\0') {
        m_own_service_name = to_wide(std::string(name));
        VITREO_TRACE("[scm] process launched as service '%s'\n", name);
    }
}

bool ScmManager::set_own_service_arguments_utf16(
    const std::vector<std::string>& encoded_arguments) {
    std::vector<std::wstring> decoded_arguments;
    decoded_arguments.reserve(encoded_arguments.size());
    for (const auto& encoded : encoded_arguments) {
        auto decoded = decode_utf16_hex(encoded);
        if (!decoded.has_value()) return false;
        decoded_arguments.push_back(std::move(*decoded));
    }
    m_own_service_arguments = std::move(decoded_arguments);
    return true;
}

void ScmManager::set_capsule(std::string capsule_root, std::string capsule_name) {
    m_capsule_root = std::move(capsule_root);
    if (!capsule_name.empty()) m_capsule_name = std::move(capsule_name);
}

bool ScmManager::is_builtin_native_service(const std::wstring& name) {
    return ascii_to_lower(name) == L"seclogon";
}

void ScmManager::install_builtin_services() {
    // Secondary Logon is the Windows service that supports "run as another
    // user" and UAC restart flows. Vitreo provides the observable operation
    // through the platform elevation broker, so no guest svchost process is
    // needed, but Windows applications must still see the real SCM entry.
    if (!service_exists(L"seclogon")) {
        ServiceConfig config;
        config.name = L"seclogon";
        config.display_name = L"Secondary Logon";
        config.image_path =
            L"%SystemRoot%\\System32\\svchost.exe -k netsvcs -p";
        config.object_name = L"LocalSystem";
        config.service_type = SERVICE_WIN32_SHARE_PROCESS;
        config.start_type = SERVICE_DEMAND_START;
        config.error_control = 1; // SERVICE_ERROR_NORMAL

        u32 error = error_codes::ERROR_SUCCESS;
        if (!create_service(config, error)) {
            VITREO_TRACE(
                "[scm] failed to install built-in seclogon service error=%u\n",
                error);
        }
    }
}

std::wstring ScmManager::service_key_path(const std::wstring& name) {
    return L"SYSTEM\\CurrentControlSet\\Services\\" + name;
}

std::string ScmManager::status_file_path(const std::wstring& name) const {
    if (m_capsule_root.empty()) return {};
    return m_capsule_root + "/runtime/services/" + to_narrow(ascii_to_lower(name)) +
           ".status";
}

// ---- Handles ----------------------------------------------------------------

u32 ScmManager::open_manager_handle(u32 access) {
    // winsvc.h generic mapping for the SCM object.
    constexpr u32 kAll = 0x000F003Fu;
    u32 mapped = access & ~0xF0000000u;
    if (access & 0x10000000u) mapped |= kAll;                      // GENERIC_ALL
    if (access & 0x80000000u) mapped |= 0x00020000u | 0x4u | 0x10u; // GENERIC_READ
    if (access & 0x40000000u) mapped |= 0x00020000u | 0x2u | 0x20u; // GENERIC_WRITE
    if (access & 0x20000000u) mapped |= 0x00020000u | 0x1u | 0x8u;  // GENERIC_EXECUTE
    std::lock_guard<std::mutex> lock(m_mutex);
    const u32 handle = m_next_handle++;
    m_handles.emplace(handle, std::wstring{});
    m_manager_access[handle] = mapped;
    return handle;
}

u32 ScmManager::manager_access(u32 handle) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_manager_access.find(handle);
    return it == m_manager_access.end() ? 0 : it->second;
}

std::string ScmManager::db_lock_path() const {
    if (m_capsule_root.empty()) return {};
    return m_capsule_root + "/runtime/services/.dblock";
}

u32 ScmManager::lock_database(u32& lock_out) {
    constexpr u32 kErrorServiceDatabaseLocked = 1055;
    lock_out = 0;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_db_lock != 0) return kErrorServiceDatabaseLocked;
    const std::string path = db_lock_path();
    const u64 now = static_cast<u64>(::time(nullptr));
    if (!path.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
        const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0) return error_codes::ERROR_ACCESS_DENIED;
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            ::close(fd);
            return kErrorServiceDatabaseLocked;
        }
        // Holder record for QueryServiceLockStatus in other processes.
        const std::string record = std::to_string(now) + "\n.\\" +
                                   to_narrow(SecurityStubs::user_name());
        (void)::ftruncate(fd, 0);
        (void)::pwrite(fd, record.data(), record.size(), 0);
        m_db_lock_fd = fd;
    }
    m_db_lock = 0x5C100000u | (m_next_handle++ & 0xFFFFu);
    m_db_lock_time = now;
    lock_out = m_db_lock;
    return 0;
}

bool ScmManager::unlock_database(u32 lock) {
    std::lock_guard<std::mutex> guard(m_mutex);
    if (lock == 0 || lock != m_db_lock) return false;
    if (m_db_lock_fd >= 0) {
        (void)::ftruncate(m_db_lock_fd, 0);
        (void)::flock(m_db_lock_fd, LOCK_UN);
        ::close(m_db_lock_fd);
        m_db_lock_fd = -1;
    }
    m_db_lock = 0;
    return true;
}

ScmManager::LockStatus ScmManager::database_lock_status() {
    LockStatus st;
    const u64 now = static_cast<u64>(::time(nullptr));
    std::lock_guard<std::mutex> guard(m_mutex);
    if (m_db_lock != 0) {
        st.locked = true;
        st.owner = L".\\" + SecurityStubs::user_name();
        st.duration = static_cast<u32>(now - m_db_lock_time);
        return st;
    }
    const std::string path = db_lock_path();
    if (path.empty()) return st;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return st;
    if (::flock(fd, LOCK_SH | LOCK_NB) == 0) {   // nobody holds it
        (void)::flock(fd, LOCK_UN);
        ::close(fd);
        return st;
    }
    char buf[256] = {};
    const ssize_t n = ::pread(fd, buf, sizeof(buf) - 1, 0);
    ::close(fd);
    st.locked = true;
    const std::string record(buf, n > 0 ? static_cast<usize>(n) : 0);
    const usize nl = record.find('\n');
    if (nl != std::string::npos) {
        const u64 since = std::strtoull(record.c_str(), nullptr, 10);
        st.duration = since <= now ? static_cast<u32>(now - since) : 0;
        for (char c : record.substr(nl + 1)) st.owner.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    }
    return st;
}

u32 ScmManager::open_service_handle(const std::wstring& name) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const u32 handle = m_next_handle++;
    m_handles.emplace(handle, name);
    return handle;
}

std::optional<std::wstring> ScmManager::handle_service_name(u32 handle) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_handles.find(handle);
    if (it == m_handles.end() || it->second.empty()) return std::nullopt;
    return it->second;
}

bool ScmManager::is_manager_handle(u32 handle) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_handles.find(handle);
    return it != m_handles.end() && it->second.empty();
}

bool ScmManager::close_handle(u32 handle) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_handles.erase(handle) != 0;
}

// =============================================================================
// Thunks
// =============================================================================

DllExports create_advapi32_scm_thunks(ScmManager& scm) {
    DllExports exports;

    register_scm_open_start_exports(scm, exports);
    register_scm_status_control_exports(scm, exports);
    register_scm_config_exports(scm, exports);
    register_scm_service_side_exports(scm, exports);

    return exports;
}

} // namespace vitreo::winapi::advapi32
