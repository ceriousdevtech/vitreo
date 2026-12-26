// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_session_services.hpp
/// @brief The Media Session's own services: the topology-node attribute
/// editor (MF_TOPONODE_ATTRIBUTE_EDITOR_SERVICE), the work queue services
/// (MF_WORKQUEUE_SERVICES) and the local MFT registration service
/// (MF_LOCAL_MFT_REGISTRATION_SERVICE).
///
/// Contract sources: Learn IMFTopologyNodeAttributeEditor::
/// UpdateNodeAttributes, MFTOPONODE_ATTRIBUTE_UPDATE, MF_TOPONODE_MEDIASTOP,
/// IMFWorkQueueServices / IMFWorkQueueServicesEx (each method),
/// IMFLocalMFTRegistration::RegisterMFTs, MFT_REGISTRATION_INFO; mfidl.h
/// (vtables and structure layouts); and the winoracle recording
/// mf_m6_session_probe{64,32}.expected section == Session services:
///  - Each service is one object of its own ("... -> 00000000 other"),
///    answered in every state until Shutdown (then MF_E_SHUTDOWN).
///  - UpdateNodeAttributes: a TOPOID other than the current topology's is
///    E_INVALIDARG; zero updates, an unknown node id and any attribute type
///    succeed; the caller's and the full topology's node attributes do not
///    change ("partial / full source 0 MEDIASTOP -> c00d36e6");
///    MF_TOPONODE_MEDIASTOP on a source node ends that stream at the first
///    sample starting at or after it ("stop source 0 audio grabber:
///    samples=24 ... last=4906666" for 5000000).
///  - Work queue services: without a topology the topology queues'
///    registration is E_UNEXPECTED, with one it completes S_OK; a topology
///    work-queue id no node names is E_INVALIDARG for its class, task id and
///    priority (out-parameters untouched); the platform queue methods are
///    mfplat's MMCSS functions (MFBeginRegisterWorkQueueWithMMCSS(Ex) ...),
///    with their recorded results.
///
/// Deviations: a NULL MFTOPONODE_ATTRIBUTE_UPDATE array with a non-zero
/// count faults inside Windows' session ("UpdateNodeAttributes(NULL):
/// exception c0000005", recorded before the row was dropped from the probe
/// because the fault left the session's lock held); Vitreo returns
/// E_POINTER. Topology work queues named by MF_TOPONODE_WORKQUEUE_ID are not
/// recorded: their MMCSS getters fail as an unnamed id does, with one
/// UNIMPLEMENTED line, until recorded.
///
/// Threading: the objects hold the session weakly and call it, which takes
/// its execution lock.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"

#include <memory>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mf {

class MfMediaSessionObject;

class MfAttributeEditorObject final : public MfObject {
public:
    MfAttributeEditorObject(MfPlatManager& mgr, std::weak_ptr<MfMediaSessionObject> session)
        : m_mgr(mgr), m_session(std::move(session)) {}
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;

private:
    MfPlatManager& m_mgr;
    std::weak_ptr<MfMediaSessionObject> m_session;
};

class MfWorkQueueServicesObject final : public MfObject {
public:
    MfWorkQueueServicesObject(MfPlatManager& mgr, std::weak_ptr<MfMediaSessionObject> session)
        : m_mgr(mgr), m_session(std::move(session)) {}
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;

private:
    MfPlatManager& m_mgr;
    std::weak_ptr<MfMediaSessionObject> m_session;
};

class MfLocalMftRegistrationObject final : public MfObject {
public:
    explicit MfLocalMftRegistrationObject(MfPlatManager& mgr) : m_mgr(mgr) {}
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;

private:
    MfPlatManager& m_mgr;
};

}  // namespace vitreo::winapi::mf
