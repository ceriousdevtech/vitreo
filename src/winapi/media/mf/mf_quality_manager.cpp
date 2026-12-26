// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mf/mf_quality_manager.hpp"

#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"

namespace vitreo::winapi::inline mf {

namespace {

using namespace mfsession;

constexpr u32 kSOk = 0, kEPointer = 0x80004003u, kENotImpl = 0x80004001u, kEOutOfMemory = 0x8007000Eu;
// IMFQualityManager slots (mfidl.h).
enum : u32 { kNotifyTopology = 3, kNotifyPresentationClock, kNotifyProcessInput, kNotifyProcessOutput,
             kNotifyQualityEvent, kShutdown };
// IMFClockStateSink slots: OnClockStart .. OnClockSetRate.
enum : u32 { kOnClockStart = 3, kOnClockSetRate = 7 };

}  // namespace

std::optional<MfIface> MfStandardQualityManagerObject::query(const MfGuid& iid) const {
    // "quality QI {8d009d86-...} -> 00000000", "IID_IMFClockStateSink -> 00000000"; every
    // other recorded interface (IMFTimer, IMFQualityAdvise(2), IMFGetService, IMFShutdown,
    // IMFAttributes, ...) -> 80004002.
    if (iid == IID_IMFQualityManager) return MfIface::QualityManager;
    if (iid == IID_IMFClockStateSink) return MfIface::ClockStateSink;
    return std::nullopt;
}

u64 MfStandardQualityManagerObject::call(MfIface iface, u32 slot, Marshaler& m) {
    if (iface == MfIface::ClockStateSink) {
        // "quality run OnClockStart / Stop / Pause / Restart / SetRate direct -> 00000000",
        // "OnClockStart after Shutdown -> 00000000".
        return slot >= kOnClockStart && slot <= kOnClockSetRate ? kSOk : kENotImpl;
    }
    if (iface != MfIface::QualityManager) return kENotImpl;
    if (slot == kShutdown) return shutdown(m);
    if (slot == kNotifyProcessInput || slot == kNotifyProcessOutput || slot == kNotifyQualityEvent) {
        // "NotifyProcessInput running -> c00da02c" and every other recorded state;
        // "... after Shutdown -> c00d3e85".
        std::lock_guard<std::mutex> lock(m_mu);
        return m_shutdown ? kMF_E_SHUTDOWN : kMF_E_QM_INVALIDSTATE;
    }
    if (slot != kNotifyTopology && slot != kNotifyPresentationClock) return kENotImpl;
    const GuestAddr obj = m.arg_ptr(1);
    {
        std::lock_guard<std::mutex> lock(m_mu);
        // "NotifyTopology(NULL) after Shutdown -> c00d3e85".
        if (m_shutdown) return kMF_E_SHUTDOWN;
    }
    // "NotifyPresentationClock(NULL) -> 80004003" (the clock held stays: "quality released the
    // clock -> no"); "NotifyTopology(NULL) -> 00000000".
    if (slot == kNotifyPresentationClock && obj == 0) return kEPointer;
    if (obj) m_rt.add_ref(m, obj);  // "quality holds the clock -> yes"
    GuestAddr drop = 0;
    u32 hr = kSOk;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        GuestAddr& held = slot == kNotifyTopology ? m_topology : m_clock;
        if (m_shutdown) {
            drop = obj;
            hr = kMF_E_SHUTDOWN;
        } else {
            drop = held;
            held = obj;
        }
    }
    if (drop) (void)m_rt.release(m, drop);
    return hr;
}

u32 MfStandardQualityManagerObject::shutdown(Marshaler& m) {
    GuestAddr t = 0, c = 0;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        // "quality Shutdown twice -> 00000000".
        m_shutdown = true;
        t = m_topology;
        c = m_clock;
        m_topology = m_clock = 0;
    }
    // "quality released the clock at Shutdown -> yes".
    if (t) (void)m_rt.release(m, t);
    if (c) (void)m_rt.release(m, c);
    return kSOk;
}

void MfStandardQualityManagerObject::on_final_release(Marshaler& m) { (void)shutdown(m); }

u32 mf_create_standard_quality_manager(MfPlatManager& mgr, Marshaler& m, GuestAddr out) {
    if (out == 0) return kEPointer;  // "MFCreateStandardQualityManager(NULL) -> 80004003"
    auto obj = std::make_shared<MfStandardQualityManagerObject>(mgr.runtime());
    const GuestAddr cell = mgr.table().create(m, obj, MfIface::QualityManager);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return kEOutOfMemory;
    }
    if (m.write_ptr(out, cell).is_err()) {
        (void)mgr.table().release(m, cell);
        return kEPointer;
    }
    return kSOk;
}

}  // namespace vitreo::winapi::mf
