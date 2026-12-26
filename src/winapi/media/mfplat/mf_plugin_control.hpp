// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_plugin_control.hpp
/// @brief The process-wide plug-in control (MFGetPluginControl,
/// IMFPluginControl / IMFPluginControl2): preferred CLSIDs by selector,
/// disabled CLSIDs and the plug-in policy that MFTEnumEx's sort-and-filter
/// step and (from M5) the source resolver consult.
///
/// Contract sources: Learn IMFPluginControl (per-process; lists start from
/// the registry), IMFPluginControl2::SetPolicy, MFGetPluginControl; mfidl.h
/// (vtable, MF_Plugin_Type_*, MF_PLUGIN_CONTROL_POLICY);
/// mf_m2_registry_probe "== Plugin control" and "== Deferred faulting calls"
/// rows for every result Learn leaves open (cited in the .cpp).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline mfplat {

/// MF_Plugin_Type (mfidl.h).
inline constexpr u32 kPluginTypeMft = 0;
inline constexpr u32 kPluginTypeMediaSource = 1;
inline constexpr u32 kPluginTypeMftMatchOutputType = 2;
inline constexpr u32 kPluginTypeOther = 0xFFFFFFFFu;

class MfPluginControl {
public:
    explicit MfPluginControl(MfRuntime& rt) : m_rt(rt) {}
    MfPluginControl(const MfPluginControl&) = delete;
    MfPluginControl& operator=(const MfPluginControl&) = delete;

    /// Seeds the lists once from Transforms\Preferred (MF_Plugin_Type_MFT)
    /// and Transforms\PreferredByOutputType (MF_Plugin_Type_MFT_MatchOutputType)
    /// in the caller's view. MediaSource starts empty (M5 seeds it).
    void ensure_seeded(bool wow32);

    // ---- host queries (enumeration) ---------------------------------------
    [[nodiscard]] std::optional<MfGuid> preferred(u32 type, std::u16string_view selector) const;
    [[nodiscard]] bool disabled(u32 type, const MfGuid& clsid) const;
    [[nodiscard]] u32 policy() const;

    // ---- IMFPluginControl2 (HRESULTs) -----------------------------------------
    [[nodiscard]] u32 get_preferred_clsid(Marshaler& m, u32 type, GuestAddr selector, GuestAddr out);
    [[nodiscard]] u32 get_preferred_clsid_by_index(Marshaler& m, u32 type, u32 index, GuestAddr selector_out,
                                                   GuestAddr clsid_out);
    [[nodiscard]] u32 set_preferred_clsid(Marshaler& m, u32 type, GuestAddr selector, GuestAddr clsid);
    [[nodiscard]] u32 is_disabled(Marshaler& m, u32 type, GuestAddr clsid);
    [[nodiscard]] u32 get_disabled_by_index(Marshaler& m, u32 type, u32 index, GuestAddr out);
    [[nodiscard]] u32 set_disabled(Marshaler& m, u32 type, GuestAddr clsid, u32 disabled);
    [[nodiscard]] u32 set_policy(u32 policy);

    /// MFGetPluginControl: the one process-wide object.
    [[nodiscard]] u32 get_object(Marshaler& m, GuestAddr out);

private:
    struct Preferred {
        u32 type;
        std::u16string selector;
        MfGuid clsid;
    };
    [[nodiscard]] static bool valid_type(u32 type);

    MfRuntime& m_rt;
    mutable std::mutex m_mutex;
    bool m_seeded{false};
    std::vector<Preferred> m_preferred;
    std::vector<std::pair<u32, MfGuid>> m_disabled;
    u32 m_policy{0};
    GuestAddr m_cell{0};  // created once; this component keeps the reference it was created with
};

/// IMFPluginControl2 cell (answers IMFPluginControl too).
class MfPluginControlObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::PluginControl;
    explicit MfPluginControlObject(MfPluginControl& pc) : m_pc(pc) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;

private:
    MfPluginControl& m_pc;
};

} // namespace vitreo::winapi::mfplat
