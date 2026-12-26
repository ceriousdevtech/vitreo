#pragma once

/// @file registry.hpp
/// @brief Capsule registry -- Windows registry emulation (REG-001)
///
/// Provides an in-memory registry with the four standard root hives
/// (HKCR, HKCU, HKLM, HKU). All key lookups are case-insensitive and use
/// backslash separators, matching native Windows behaviour.

#include <vitreo/common.hpp>
#include "capsule/registry/hive.hpp"

#include <optional>

#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::capsule {

// =============================================================================
// Handle type
// =============================================================================

/// Opaque handle to an open registry key.
using RegHandle = u64;

/// The registry view an open, create or delete addresses (Learn, "Registry
/// Redirector", "Accessing an Alternate Registry View"). Default takes the
/// view of the parent handle; a predefined root handle has the view of the
/// process (32-bit for a WOW64 process). Native64 is KEY_WOW64_64KEY and
/// Wow32 is KEY_WOW64_32KEY.
enum class RegView : u8 { Default = 0, Native64 = 1, Wow32 = 2 };

/// Well-known root key handles (match Win32 constants).
constexpr RegHandle HKEY_CLASSES_ROOT  = 0x80000000u;
constexpr RegHandle HKEY_CURRENT_USER  = 0x80000001u;
constexpr RegHandle HKEY_LOCAL_MACHINE = 0x80000002u;
constexpr RegHandle HKEY_USERS         = 0x80000003u;

// =============================================================================
// Registry
// =============================================================================

/// Full in-memory Windows registry emulation.
///
/// Usage:
/// @code
///     Registry reg;
///     auto h = reg.open_key(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Vitreo", true);
///     reg.set_value(h.value(), L"Version", RegValue{RegType::Sz, L"1.0"s});
///     auto val = reg.query_value(h.value(), L"Version");
/// @endcode
class Registry {
public:
    Registry();
    ~Registry();
    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;

    /// Open or create a key under `parent`. If `create` is true the key (and
    /// all intermediate keys) are created when they do not exist. Returns the
    /// handle on success, or `Error::NotFound` / `Error::InvalidHandle`.
    [[nodiscard]] Result<RegHandle, Error> open_key(RegHandle parent,
                                                     std::wstring_view subkey,
                                                     bool create);

    /// open_key in an explicit registry view. The new handle carries the
    /// view, so later opens relative to it without a view flag stay in it
    /// (tests/oracle_data/wow64_registry_probe*.expected, from_s32_* /
    /// from_s64_*). `created` reports whether the key was created.
    [[nodiscard]] Result<RegHandle, Error> open_key(RegHandle parent,
                                                     std::wstring_view subkey,
                                                     bool create, RegView view,
                                                     bool* created = nullptr);

    /// A handle to predefined root `root` that carries `view`, for host code
    /// that writes on behalf of a component of a given bitness (a Windows
    /// Installer component, an InprocServer32 of either bitness). Owned by
    /// the registry; close_key ignores it.
    [[nodiscard]] RegHandle view_root(RegHandle root, RegView view);

    /// This process is a 32-bit (WOW64) process: predefined roots and
    /// handles opened without a view flag use the 32-bit view. The capsule
    /// itself always stores the 64-bit Windows layout, with the 32-bit view
    /// in the WOW6432Node keys, so 32- and 64-bit processes share one store.
    void set_wow64_process(bool wow64);
    [[nodiscard]] bool wow64_process() const;

    /// Close a previously opened handle. Root handles are silently ignored.
    void close_key(RegHandle handle);

    /// Query a named value under `key`. Use an empty name for the default
    /// value. Returns `Error::NotFound` when the value does not exist.
    [[nodiscard]] Result<RegValue, Error> query_value(RegHandle key,
                                                      std::wstring_view name);

    /// Set (create or overwrite) a named value under `key`.
    VoidResult set_value(RegHandle key,
                         std::wstring_view name,
                         const RegValue& value);

    /// Delete a named value under `key`.
    VoidResult delete_value(RegHandle key,
                            std::wstring_view name);

    /// Delete the subkey `subkey` beneath `parent`.
    ///
    /// Matches RegDeleteKey: the subkey must exist, and -- as on Windows NT --
    /// it must have no subkeys of its own. Returns NotFound when absent and
    /// AccessDenied when it still has children, so callers can report the
    /// Win32 error the guest expects instead of claiming a delete happened.
    [[nodiscard]] Result<void, Error> delete_key(RegHandle parent,
                                                 std::wstring_view subkey,
                                                 RegView view = RegView::Default);

    /// Rename a key/subtree in its current parent, preserving live handles.
    /// Empty subkey names the supplied key itself. Merged HKCR and hive-root
    /// renames require separate contracts and return NotSupported.
    [[nodiscard]] VoidResult rename_key(RegHandle key,
        std::wstring_view subkey, std::wstring_view new_name);

    /// List the subkey names immediately under `key`.
    [[nodiscard]] Result<std::vector<std::wstring>, Error>
    enum_keys(RegHandle key);

    /// List the value names stored under `key`.
    [[nodiscard]] Result<std::vector<std::wstring>, Error>
    enum_values(RegHandle key);

    /// Return a stable, case-folded full path for an open key. This is used by
    /// Win32 registry-change notification matching without exposing RegNode
    /// pointers across the capsule/WinAPI boundary.
    [[nodiscard]] std::optional<std::wstring>
    canonical_key_path(RegHandle key) const;

    // -------------------------------------------------------------------------
    // Persistence
    // -------------------------------------------------------------------------

    /// A physical key path, root name first ({"HKEY_LOCAL_MACHINE",
    /// "SOFTWARE", "WOW6432Node", ...}).
    using KeyPath = std::vector<std::wstring>;

    /// The physical path of the key `key` names. An HKEY_CLASSES_ROOT
    /// handle names the backing key it reads (the per-user class key when it
    /// exists, else the machine one); the merged root itself names the
    /// machine key. nullopt for an invalid handle.
    [[nodiscard]] std::optional<KeyPath> physical_path(RegHandle key) const;

    /// The security descriptor stored with the key at `path`: nullopt when
    /// the key does not exist, an empty vector when it stores none.
    [[nodiscard]] std::optional<std::vector<u8>> security_at(const KeyPath& path) const;

    /// The descriptors stored with each key along `path` (index 0 = the hive
    /// root, empty where none is stored), in one journal sync; nullopt when
    /// the key does not exist.
    [[nodiscard]] std::optional<std::vector<std::vector<u8>>> security_chain(const KeyPath& path) const;

    /// The capsule's hives were written before keys carried descriptors
    /// (no "# Vitreo Key Security: enforced" header): their installers ran
    /// without stored descriptors, so key access is not enforced.
    [[nodiscard]] bool key_security_legacy() const;

    /// Store `sd` (empty clears it) with the existing key at `path`; peers
    /// see it through the live journal and save() persists it.
    VoidResult set_security_at(const KeyPath& path, std::vector<u8> sd);

    /// The subkey names (case kept) of the key at `path`; empty when absent.
    [[nodiscard]] std::vector<std::wstring> child_names_at(const KeyPath& path) const;

    /// Save all hives to JSON files in the given directory.
    /// Creates HKCR.json, HKCU.json, HKLM.json, HKU.json.
    void save(const std::filesystem::path& registry_dir);

    /// Load all hives from JSON files in the given directory.
    /// Missing files are silently skipped (hive keeps init_defaults data).
    void load(const std::filesystem::path& registry_dir);

    /// The WOW64 registry redirector: the physical path (root name first,
    /// e.g. {"HKEY_LOCAL_MACHINE", "SOFTWARE", "WOW6432Node", ...}) that
    /// `path` names in the 32-bit (`wow32`) or 64-bit view. Public for tests.
    [[nodiscard]] static std::vector<std::wstring> redirect_path(
        std::vector<std::wstring> path, bool wow32);

private:
    using Path = std::vector<std::wstring>;

    struct MergedKeyBinding {
        RegNode* user{nullptr};
        RegNode* machine{nullptr};
        std::wstring relative_path;
        bool wow32{false};
        Path user_path;     ///< physical path of the per-user classes key
        Path machine_path;  ///< physical path of the machine classes key
    };

    /// View and physical path of a non-merged handle.
    struct HandleInfo {
        RegView view{RegView::Default};
        Path path;
    };

    [[nodiscard]] bool handle_is_wow32(RegHandle handle) const;
    [[nodiscard]] RegNode* root_node(const std::wstring& name) const;
    RegNode* walk_physical(const Path& path, bool create);
    [[nodiscard]] static std::wstring path_string(const Path& path);
    /// `path` joined with its case kept, for live-journal records.
    [[nodiscard]] static std::wstring journal_path(const Path& path);
    void forget_handles_to(RegNode* node);
    VoidResult rename_physical(const Path& source, std::wstring_view new_name);
    Result<void, Error> delete_physical(const Path& path);
    void add_link_children(const Path& path,
                           std::map<std::wstring, std::wstring,
                                    RegCaseInsensitive>& names);

    /// Resolve a handle to its RegNode. Returns nullptr on invalid handle.
    RegNode* resolve(RegHandle handle) const;

    /// Walk (and optionally create) a path from `root` node.
    RegNode* walk_path(RegNode* root,
                       const std::vector<std::wstring>& parts,
                       bool create);

    using SnapshotOffsets = std::map<std::wstring, u64, RegCaseInsensitive>;
    void sync_live_journal(const SnapshotOffsets* snapshot_offsets = nullptr);
    void record_live_key(std::wstring_view canonical_path);
    void record_live_value(std::wstring_view canonical_path,
                           std::wstring_view name,
                           const RegValue& value);
    void record_live_value_delete(std::wstring_view canonical_path,
                                  std::wstring_view name);
    void record_live_key_delete(std::wstring_view canonical_path);
    void record_live_security(std::wstring_view canonical_path, const std::vector<u8>& sd);
    void record_live_key_rename(std::wstring_view canonical_path,
                                std::wstring_view new_name);
    void append_live_record(std::string record);
    void apply_live_record(std::string_view record);
    RegNode* live_write_node(std::wstring_view canonical_path, bool create);
    void live_delete_node(std::wstring_view canonical_path);

    // Root hive nodes --------------------------------------------------------
    std::unique_ptr<RegNode> m_hkcr;
    std::unique_ptr<RegNode> m_hkcu;
    std::unique_ptr<RegNode> m_hklm;
    std::unique_ptr<RegNode> m_hku;

    // Handle bookkeeping -----------------------------------------------------
    RegHandle m_next_handle{0x1};  // first non-root handle
    std::map<RegHandle, RegNode*> m_handles;
    std::map<RegHandle, MergedKeyBinding> m_merged_handles;
    std::map<RegHandle, HandleInfo> m_handle_info;
    std::map<std::pair<RegHandle, RegView>, RegHandle> m_view_roots;
    bool m_wow64_process{false};
    std::vector<std::unique_ptr<RegNode>> m_live_retired_nodes;

    mutable std::recursive_mutex m_mutex;
    bool m_key_security_legacy{false};
    std::filesystem::path m_registry_dir;
    u64 m_live_journal_offset{0};

    /// The capsule's users: every process that loaded its registry holds a
    /// shared lock on `live.users` until it ends. Takes the lock and returns
    /// whether this process is the only one (it then holds it exclusively).
    [[nodiscard]] bool join_users(const std::filesystem::path& registry_dir);
    /// The journal carries changes between running processes. With none but
    /// this one it has no reader: its content goes into the hives and it
    /// starts again empty.
    void restart_journal();
    /// Writes every hive, each saying it includes the journal up to
    /// @p journal_offset. False when one could not be replaced.
    [[nodiscard]] bool write_hives(const std::filesystem::path& registry_dir, u64 journal_offset);
    int m_users_fd{-1};

    /// Pre-populate default registry entries.
    void init_defaults();
    void seed_version_defaults();
    void seed_msxml_classes();
    void seed_script_classes();
    void seed_crypto_provider_defaults();
    void seed_media_classes();
    void seed_wmi_classes();  ///< init_defaults_wmi.cpp
    void seed_command_script_classes();
    void seed_inbox_document_classes();
    void seed_shell_folder_defaults();
    void seed_service_and_device_defaults();
    void seed_wow64_view_defaults();
};

} // namespace vitreo::capsule
