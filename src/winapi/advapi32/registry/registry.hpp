#pragma once

/// @file registry.hpp
/// @brief advapi32 registry API thunks (WIN32-060)

#include <vitreo/common.hpp>
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "capsule/registry/registry.hpp"

#include <condition_variable>
#include <memory>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <optional>
#include <string>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline advapi32 {

class RegistryKeySecurity;

// =============================================================================
// Win32 Error Codes (registry-related)
// =============================================================================

constexpr u32 ERROR_SUCCESS        = 0;
constexpr u32 ERROR_FILE_NOT_FOUND = 2;
constexpr u32 ERROR_ACCESS_DENIED  = 5;
constexpr u32 ERROR_INVALID_HANDLE = 6;
constexpr u32 ERROR_INVALID_PARAMETER = 87;
constexpr u32 ERROR_CALL_NOT_IMPLEMENTED = 120;
constexpr u32 ERROR_MORE_DATA      = 234;
constexpr u32 ERROR_NO_MORE_ITEMS = 259;
constexpr u32 ERROR_NOACCESS      = 998;
constexpr u32 ERROR_UNSUPPORTED_TYPE = 1630;

// =============================================================================
// Win32 Registry Types
// =============================================================================

constexpr u32 REG_NONE      = 0;
constexpr u32 REG_SZ        = 1;
constexpr u32 REG_EXPAND_SZ = 2;
constexpr u32 REG_BINARY    = 3;
constexpr u32 REG_DWORD     = 4;
constexpr u32 REG_MULTI_SZ  = 7;
constexpr u32 REG_QWORD     = 11;

// =============================================================================
// Disposition constants for RegCreateKeyEx
// =============================================================================

constexpr u32 REG_CREATED_NEW_KEY     = 1;
constexpr u32 REG_OPENED_EXISTING_KEY = 2;

// =============================================================================
// RegistryThunks
// =============================================================================

/// Registry thunk manager -- bridges Win32 API calls to capsule Registry.
///
/// Each method corresponds to one Win32 registry function and returns a
/// Win32 error code (ERROR_SUCCESS on success).
class RegistryThunks {
public:
    RegistryThunks(capsule::Registry& registry, HandleTable& handles);

    // No copy / no move (reference members)
    RegistryThunks(const RegistryThunks&) = delete;
    RegistryThunks& operator=(const RegistryThunks&) = delete;

    void set_sync_manager(SyncManager* manager) noexcept {
        m_sync_manager = manager;
    }
    void set_environment_manager(EnvironmentManager* manager) noexcept {
        m_environment_manager = manager;
    }

    // -------------------------------------------------------------------------
    // Win32 API implementations
    // -------------------------------------------------------------------------

    u32 reg_open_key_ex_w(u64 hkey, const std::wstring& subkey, u32 options,
                          u32 sam_desired, u64* result_handle);

    u32 reg_open_key_ex_a(u64 hkey, const std::string& subkey, u32 options,
                          u32 sam_desired, u64* result_handle);

    /// RegCreateKeyEx core. `sam_desired` carries the KEY_WOW64_* view.
    /// `creator_sd` is lpSecurityAttributes->lpSecurityDescriptor as a
    /// self-relative descriptor (null/empty: none); a key it creates stores it.
    u32 reg_create_key_ex_w(u64 hkey, const std::wstring& subkey,
                            u64* result_handle, u32* disposition,
                            u32 sam_desired = 0x02000000u /* MAXIMUM_ALLOWED: internal callers get a usable handle */,
                            const std::vector<u8>* creator_sd = nullptr);

    u32 reg_create_key_ex_a(u64 hkey, const std::string& subkey,
                            u64* result_handle, u32* disposition,
                            u32 sam_desired = 0x02000000u /* MAXIMUM_ALLOWED: internal callers get a usable handle */,
                            const std::vector<u8>* creator_sd = nullptr);

    u32 reg_open_key_a(u64 hkey, const std::string& subkey,
                       u64* result_handle);

    u32 reg_connect_registry(u64 hkey, u64* result_handle);

    u32 reg_query_value_ex_w(u64 hkey, const std::wstring& value_name,
                             u32* type_out, u8* data_out, u32* data_size);

    u32 reg_query_value_ex_a(u64 hkey, const std::string& value_name,
                             u32* type_out, u8* data_out, u32* data_size);

    u32 reg_get_value_w(u64 hkey, const std::wstring& subkey,
                        const std::wstring& value_name, u32 flags,
                        u32* type_out, u8* data_out, u32* data_size);

    u32 reg_get_value_a(u64 hkey, const std::string& subkey,
                        const std::string& value_name, u32 flags,
                        u32* type_out, u8* data_out, u32* data_size);

    u32 reg_set_value_ex_w(u64 hkey, const std::wstring& value_name,
                           u32 type, const u8* data, u32 data_size);

    u32 reg_set_value_ex_a(u64 hkey, const std::string& value_name,
                           u32 type, const u8* data, u32 data_size);

    u32 reg_set_key_value_w(u64 hkey, const std::wstring& subkey,
                            const std::wstring& value_name, u32 type,
                            const u8* data, u32 data_size);

    u32 reg_delete_value_w(u64 hkey, const std::wstring& value_name);

    u32 reg_delete_key_value_w(u64 hkey, const std::wstring& subkey,
                               const std::wstring& value_name);

    u32 reg_close_key(u64 hkey, bool guest_is_64bit = false);
    u32 reg_rename_key(u64 hkey, const std::wstring& subkey, const std::wstring& new_name);

    /// The registration NtNotifyChangeKey and NtNotifyChangeMultipleKeys
    /// make on an open key handle (nt_notify_key_probe): STATUS_INVALID_HANDLE
    /// for an unknown or predefined handle, STATUS_OBJECT_TYPE_MISMATCH for a
    /// handle that is not a key, STATUS_INVALID_PARAMETER for filter bits
    /// outside REG_NOTIFY_CHANGE_* (REG_NOTIFY_THREAD_AGNOSTIC included);
    /// otherwise 0 with @p complete called later. A filter of 0 is accepted
    /// and never completes but by cleanup.
    u32 nt_register_key_watch(u64 hkey, bool watch_subtree, u32 filter,
                              std::function<void(u32 status)> complete);

    u32 reg_notify_change_key_value(u64 hkey, bool watch_subtree,
                                    u32 notify_filter, Handle event,
                                    bool asynchronous);

    u32 reg_enum_key_ex_w(u64 hkey, u32 index, std::wstring& name_out);

    u32 reg_enum_value_w(u64 hkey, u32 index, std::wstring& name_out,
                         u32* type_out, u8* data_out, u32* data_size);

    /// RegEnumValue core: the index-th value's name and stored value.
    /// ERROR_INVALID_HANDLE for an unknown key, ERROR_NO_MORE_ITEMS past the
    /// end. The entry points apply the W/A buffer rules
    /// (s4_registry_probe.expected enumw_* / enuma_*).
    u32 reg_enum_value_entry(u64 hkey, u32 index, std::wstring& name_out,
                             capsule::RegValue& value_out);

    u32 reg_query_value_w(u64 hkey, const std::wstring& subkey,
                          u8* data_out, u32* data_size);

    u32 reg_enum_key_ex_a(u64 hkey, u32 index, std::string& name_out);

    /// RegDeleteKey core. Deletes `subkey` under `hkey`, refusing (as Windows
    /// NT does) when the subkey still has subkeys of its own.
    u32 reg_delete_key(u64 hkey, const std::wstring& subkey,
                       capsule::RegView view = capsule::RegView::Default);

    /// RegDeleteKeyExW core: deletes `subkey` in the view samDesired names
    /// (KEY_WOW64_32KEY / KEY_WOW64_64KEY; other access bits are ignored).
    u32 reg_delete_key_ex(u64 hkey, const std::wstring& subkey,
                          u32 sam_desired, u32 reserved);

    /// RegDeleteTree: recursively delete subkeys and values. `subkey` empty
    /// means clear `hkey` in place (the key itself remains).
    u32 reg_delete_tree(u64 hkey, const std::wstring& subkey);

    /// Key metadata for RegQueryInfoKey. Despite the name this returns only
    /// counts and lengths -- no strings -- so both the ANSI and wide entry
    /// points share it. Lengths are in characters, excluding the terminator,
    /// which is what callers add before allocating.
    u32 reg_query_info_key_a(u64 hkey, u32* num_sub_keys, u32* max_subkey_len,
                             u32* num_values, u32* max_value_len,
                             u32* max_data_len);

    u32 reg_open_key_w(u64 hkey, const std::wstring& subkey,
                       u64* result_handle);

    /// The registry view samDesired's KEY_WOW64_* bits select; false when
    /// both are set (ERROR_INVALID_PARAMETER).
    [[nodiscard]] static bool wow64_view_from_sam(u32 sam_desired,
                                                  capsule::RegView& view) noexcept;

    /// True when the guest HKEY names a well-known root or a live registry
    /// handle. Lets callers report ERROR_INVALID_HANDLE without opening a key.
    [[nodiscard]] bool is_valid_key(u64 hkey) const;

    /// The full path of the key `hkey` names, case-folded to lower case and
    /// rooted at its hive ("hkey_current_user\\software\\..."); nullopt
    /// for a handle that names no key. The identity a key's security
    /// descriptor is held against (RegGetKeySecurity / RegSetKeySecurity).
    [[nodiscard]] std::optional<std::wstring> key_path(u64 hkey) const;

    /// The access `hkey` was granted, generic rights mapped through the key
    /// GENERIC_MAPPING and MAXIMUM_ALLOWED / the predefined roots standing
    /// for KEY_ALL_ACCESS (advapi32 opens the roots MAXIMUM_ALLOWED); the
    /// KEY_WOW64_* view bits are not access. nullopt when hkey names no key.
    /// What RegGetKeySecurity / RegSetKeySecurity and SE_KERNEL_OBJECT
    /// Get/SetSecurityInfo check (tools/oracle_probe/reg_handle_security_probe.c).
    [[nodiscard]] std::optional<u32> key_handle_access(u64 hkey) const;

    /// The key security model opens and creates are checked against (set by
    /// the advapi32 security layer; null: every request is granted).
    void set_key_security(RegistryKeySecurity* security) noexcept { m_key_security = security; }
    /// Called with the physical path (root name first, '\'-separated) of
    /// every key a guest opens, creates or reads through RegGetValue, before
    /// the registry is consulted: an OS component that is installed on
    /// demand (winapi/system/ntdll/loader/inbox_netfx.hpp) is installed
    /// there when a program looks at its keys.
    void set_open_observer(std::function<void(std::wstring_view)> observer) {
        m_open_observer = std::move(observer);
    }
    [[nodiscard]] capsule::Registry& capsule_registry() noexcept { return m_registry; }
    [[nodiscard]] RegistryKeySecurity* key_security() const noexcept { return m_key_security; }

    /// The physical path of the key `hkey` names (Registry::physical_path).
    [[nodiscard]] std::optional<capsule::Registry::KeyPath> physical_key_path(u64 hkey) const {
        const capsule::RegHandle handle = resolve_hkey(hkey);
        if (handle == 0) return std::nullopt;
        return m_registry.physical_path(handle);
    }

    /// The physical path of `subkey` under the predefined root `root` in
    /// `view` (for the by-name security functions), without an access check.
    [[nodiscard]] std::optional<capsule::Registry::KeyPath> physical_key_path(
        u32 root, const std::wstring& subkey, capsule::RegView view);

private:
    capsule::Registry& m_registry;
    HandleTable&       m_handles;
    SyncManager*       m_sync_manager{nullptr};
    EnvironmentManager* m_environment_manager{nullptr};
    RegistryKeySecurity* m_key_security{nullptr};
    std::function<void(std::wstring_view)> m_open_observer;
    void observe_open(capsule::RegHandle parent, const std::wstring& subkey, capsule::RegView view);

    struct SynchronousRegistryWait {
        std::mutex mutex;
        std::condition_variable cv;
        bool signaled{false};
    };
    struct RegistryWatch {
        u64 registration_hkey{0};
        std::wstring key_path;
        bool watch_subtree{false};
        u32 notify_filter{0};
        Handle event{NULL_HANDLE};
        std::shared_ptr<SynchronousRegistryWait> synchronous_wait;
        /// NtNotifyChangeKey / NtNotifyChangeMultipleKeys: called once with
        /// STATUS_NOTIFY_ENUM_DIR on a change or STATUS_NOTIFY_CLEANUP when
        /// the key handle closes.
        std::function<void(u32 status)> complete;
    };
    std::mutex m_watch_mutex;
    std::vector<RegistryWatch> m_watches;
    /// The notify block of a key handle: the filter and WatchTree of the
    /// first NtNotifyChangeKey on it govern every later request on that
    /// handle until it closes (nt_notify_key_probe "second watch tree").
    std::unordered_map<u64, std::pair<u32, bool>> m_nt_notify_blocks;

    void notify_registry_change(const std::wstring& changed_key_path,
                                u32 change_filter, bool name_change);
    void cancel_watches_for_handle(u64 hkey);

    /// Map a guest HKEY to a capsule RegHandle.
    /// Well-known root constants are returned directly; everything else is
    /// looked up in the handle table.
    [[nodiscard]] capsule::RegHandle resolve_hkey(u64 hkey) const;

public:
    /// Convert a capsule value's type to its Win32 REG_* constant.
    [[nodiscard]] static u32 reg_type_to_win32(const capsule::RegValue& v) noexcept;

    /// Serialise a RegValue into a byte buffer and return its size.
    /// If @p out is nullptr, only the required size is returned.
    [[nodiscard]] static u32 serialise_value(const capsule::RegValue& val,
                                             u8* out, u32 buf_size);

    [[nodiscard]] static u32 serialise_value_ansi(
        const capsule::RegValue& val, u8* out, u32 buf_size,
        u32* conversion_error = nullptr);
private:

    u32 query_value_ex(u64 hkey, const std::wstring& value_name, bool ansi,
                       u32* type_out, u8* data_out, u32* data_size);

    u32 query_get_value(u64 hkey, const std::wstring& subkey,
                        const std::wstring& value_name, u32 flags,
                        capsule::RegValue& value_out, u32& type_out);
};

// =============================================================================
// DLL Export Factory
// =============================================================================

/// Create the advapi32.dll registry DLL export table.
[[nodiscard]] DllExports create_advapi32_registry_thunks(RegistryThunks& thunks);

} // namespace vitreo::winapi::advapi32
