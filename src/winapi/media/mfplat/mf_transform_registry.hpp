// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_transform_registry.hpp
/// @brief Every transform registration mfplat.dll knows: persistent ones in
/// the registry (MFTRegister / MFTUnregister / MFTGetInfo), process-local
/// ones (MFTRegisterLocal / MFTRegisterLocalByCLSID and their
/// unregistration), Vitreo's packaged list (the HEVC decoder, enumerable
/// like a Store codec package without a COM class or registry key), and the
/// host classes behind built-in CLSIDs. Enumeration reads a snapshot, so no
/// lock is held while guest code runs.
///
/// Contract sources: Learn MFTRegister, MFTUnregister, MFTGetInfo,
/// MFTRegisterLocal, MFTRegisterLocalByCLSID, MFTUnregisterLocal,
/// MFTUnregisterLocalByCLSID; tests/oracle_data/mf_m2_registry_probe{64,32}
/// .expected ("== Registry schema", "== Catalogue types" MFTGetInfo rows,
/// "== Local registration", "== MFTUnregister and MFCreateTransformActivate")
/// for every case Learn leaves open.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_services.hpp"
#include "winapi/media/mfplat/mf_transform_types.hpp"

#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline mfplat {

class MfRegistry;

/// Registry paths (HKEY_LOCAL_MACHINE, recorded "== Registry schema").
inline constexpr const wchar_t* kMftTransformsKey = L"SOFTWARE\\Classes\\MediaFoundation\\Transforms";
inline constexpr const wchar_t* kMftCategoriesKey = L"SOFTWARE\\Classes\\MediaFoundation\\Transforms\\Categories";
inline constexpr const wchar_t* kMftPreferredKey = L"SOFTWARE\\Classes\\MediaFoundation\\Transforms\\Preferred";
inline constexpr const wchar_t* kMftPreferredByOutputKey =
    L"SOFTWARE\\Classes\\MediaFoundation\\Transforms\\PreferredByOutputType";
inline constexpr const wchar_t* kMftHardwareKey = L"SOFTWARE\\Microsoft\\Windows Media Foundation\\HardwareMFT";

class MfTransformRegistry {
public:
    /// Starts with Vitreo's packaged transforms (mft_install_packaged).
    explicit MfTransformRegistry(MfRuntime& rt);
    MfTransformRegistry(const MfTransformRegistry&) = delete;
    MfTransformRegistry& operator=(const MfTransformRegistry&) = delete;

    // ---- persistent (registry) ----------------------------------------------
    /// MFTRegister. The caller's bitness picks the registry view.
    [[nodiscard]] u32 register_persistent(Marshaler& m, const MfGuid& clsid, const MfGuid& category,
                                          GuestAddr name, u32 flags, u32 c_in, GuestAddr in, u32 c_out,
                                          GuestAddr out, GuestAddr attributes);
    /// The registry writer behind register_persistent (the built-in seeding
    /// uses it too). Returns an HRESULT.
    [[nodiscard]] static u32 write_persistent(MfRegistry& reg, const MftRegistration& r, bool wow32);
    /// Whether the registry already holds exactly what write_persistent would
    /// leave for @p r: its values, no others, and its category key.
    [[nodiscard]] static bool persistent_is_current(MfRegistry& reg, const MftRegistration& r, bool wow32);
    /// MFTUnregister.
    [[nodiscard]] u32 unregister_persistent(Marshaler& m, const MfGuid& clsid);
    /// MFTGetInfo(clsidMFT, pszName, ppInputTypes, pcInputTypes, ppOutputTypes,
    /// pcOutputTypes, ppAttributes).
    [[nodiscard]] u32 get_info(Marshaler& m, const MfGuid& clsid, GuestAddr name_out, GuestAddr in_out,
                               GuestAddr c_in_out, GuestAddr out_out, GuestAddr c_out_out, GuestAddr attrs_out);
    /// Registrations under Categories\<category> (every category for
    /// GUID_NULL), in registry enumeration order. Malformed entries follow
    /// the treatment documented in the .cpp; never a partial registration.
    [[nodiscard]] std::vector<MftRegistration> read_persistent(const MfGuid& category, bool wow32) const;

    // ---- process-local -------------------------------------------------------
    /// MFTRegisterLocal (@p clsid null) and MFTRegisterLocalByCLSID
    /// (@p factory 0, @p clsid the guest's REFCLSID, already read).
    [[nodiscard]] u32 register_local(Marshaler& m, GuestAddr factory, const MfGuid* clsid,
                                     const MfGuid& category, GuestAddr name, u32 flags, u32 c_in,
                                     GuestAddr in, u32 c_out, GuestAddr out);
    /// MFTUnregisterLocal; NULL unregisters every local registration.
    [[nodiscard]] u32 unregister_local(Marshaler& m, GuestAddr factory);
    [[nodiscard]] u32 unregister_local_by_clsid(Marshaler& m, const MfGuid& clsid);
    /// The platform's last MFShutdown: process-local registrations end
    /// (recorded "local survives MFShutdown+MFStartup: factory-a=0
    /// probe-a=0") and their factories are released.
    void clear_local(Marshaler& m);
    [[nodiscard]] usize local_count() const;

    // ---- packaged and host classes -----------------------------------------
    using HostFactory = std::function<u32(Marshaler&, const MfGuid& iid, GuestAddr out)>;
    /// The host implementation behind a built-in CLSID (M3/M5 register them).
    void register_host_class(const MfGuid& clsid, HostFactory f);
    [[nodiscard]] std::optional<HostFactory> host_class(const MfGuid& clsid) const;
    /// A packaged registration (Vitreo's HEVC decoder): enumerable, never in
    /// the registry. Its host factory comes with M3.
    void add_packaged(MftRegistration r);
    void register_packaged_host(std::u16string_view name, HostFactory f);
    [[nodiscard]] std::optional<HostFactory> packaged_host(std::u16string_view name) const;

    // ---- enumeration input -----------------------------------------------------
    struct Snapshot {
        std::vector<MftRegistration> local, persistent, packaged;
        /// Guest references the snapshot owns, one per factory-backed local
        /// entry (only from snapshot_for_activation). Each is handed to an
        /// activate or released by the caller with no lock held.
        std::vector<GuestAddr> factory_refs;
    };
    /// Copies of every registration in @p category (all for GUID_NULL).
    /// Local entries are in registration order. Takes no reference on a
    /// local class factory: the copy's class_factory may be unregistered and
    /// freed at any time, so it is only for inspection, never for a call.
    [[nodiscard]] Snapshot snapshot(const MfGuid& category, bool wow32) const;
    /// As snapshot(), plus a guest reference on every local class factory in
    /// the result (Snapshot::factory_refs), so enumeration can activate them
    /// while another thread runs MFTUnregisterLocal or the last MFShutdown.
    /// The registry's own references stay alive (the entry is pinned) until
    /// that AddRef is done, and no MF lock is held across a guest call.
    [[nodiscard]] Snapshot snapshot_for_activation(Marshaler& m, const MfGuid& category, bool wow32);

    [[nodiscard]] MfRegistry* registry() const { return m_rt.services.registry.get(); }

private:
    struct LocalEntry {
        MftRegistration reg;
        u32 factory_refs{0};  // references this entry holds on reg.class_factory
        u64 id{0};            // identity for pins (survives re-registration merges)
        u32 pins{0};          // snapshot_for_activation calls still taking their AddRef
    };
    [[nodiscard]] std::optional<std::wstring> find_transform_key(const MfGuid& clsid, bool wow32) const;
    /// Moves unregistered entries out: pinned ones to m_retired (their
    /// references are released by the last unpin), the rest to @p release.
    void retire_locked(std::vector<LocalEntry>& removed, std::vector<LocalEntry>& release);
    void unpin(Marshaler& m, const std::vector<u64>& ids);
    void release_entries(Marshaler& m, std::vector<LocalEntry>& entries);

    MfRuntime& m_rt;
    mutable std::mutex m_mutex;
    std::vector<LocalEntry> m_local;
    std::vector<LocalEntry> m_retired;  // unregistered while pinned
    u64 m_local_seq{0};
    u64 m_entry_ids{0};
    std::vector<MftRegistration> m_packaged;
    std::map<std::u16string, HostFactory> m_packaged_hosts;
    std::vector<std::pair<MfGuid, HostFactory>> m_host_classes;
};

} // namespace vitreo::winapi::mfplat
