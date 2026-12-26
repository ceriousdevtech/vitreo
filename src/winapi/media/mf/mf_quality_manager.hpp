// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_quality_manager.hpp
/// @brief mf.dll's standard quality manager (MFCreateStandardQualityManager):
/// IMFQualityManager and IMFClockStateSink.
///
/// Contract sources: Learn MFCreateStandardQualityManager, IMFQualityManager
/// (each method page), "Quality Manager"; mfidl.h (vtable), mferror.h
/// (MF_E_QM_INVALIDSTATE "quality management is off at this moment",
/// MF_E_SHUTDOWN); and the winoracle recording
/// mf_m6_session_probe{64,32}.expected section == Quality:
///  - QI answers IMFQualityManager and IMFClockStateSink only.
///  - NotifyTopology(NULL or a topology) S_OK, the topology kept;
///    NotifyPresentationClock(NULL) E_POINTER, a clock is AddRef'd and kept
///    ("quality holds the clock -> yes") until replaced or Shutdown.
///  - NotifyProcessInput / NotifyProcessOutput / NotifyQualityEvent answer
///    MF_E_QM_INVALIDSTATE in every recorded state (no topology, an MFT
///    node, the clock stopped / running / paused, NULL arguments): outside a
///    Media Session the manager's quality management stays off.
///  - Shutdown releases what it holds and succeeds twice; afterwards every
///    Notify* is MF_E_SHUTDOWN (NULL arguments included). IMFClockStateSink
///    answers S_OK, also after Shutdown.
///
/// Open (recorded with == Session config, not yet): what the manager does
/// inside a Media Session (MF_SESSION_QUALITY_MANAGER, the IMFQualityAdvise
/// calls on sinks and transforms). Until then nothing in Vitreo turns the
/// management on, which is the recorded standalone behaviour.
///
/// Threading: m_mu guards the state; releases happen with it released.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"

#include <mutex>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mf {

class MfStandardQualityManagerObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::QualityManager;
    explicit MfStandardQualityManagerObject(MfRuntime& rt) : m_rt(rt) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

private:
    [[nodiscard]] u32 shutdown(Marshaler& m);
    MfRuntime& m_rt;
    std::mutex m_mu;
    GuestAddr m_topology{0}, m_clock{0};
    bool m_shutdown{false};
};

/// MFCreateStandardQualityManager(ppQualityManager): NULL is E_POINTER.
[[nodiscard]] u32 mf_create_standard_quality_manager(MfPlatManager& mgr, Marshaler& m, GuestAddr out);

}  // namespace vitreo::winapi::mf
