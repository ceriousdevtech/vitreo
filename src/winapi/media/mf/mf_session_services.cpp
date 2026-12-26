// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mf/mf_session_services.hpp"

#include "winapi/media/mf/mf_session.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_async.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_transform_registry.hpp"
#include "winapi/media/mfplat/mf_work_queues.hpp"
#include "winapi/media/mft/mft_transform_object.hpp"

#include <atomic>
#include <cstdio>

namespace vitreo::winapi::inline mf {

namespace {

using namespace mfsession;

constexpr u32 kSOk = 0, kENotImpl = 0x80004001u, kEPointer = 0x80004003u, kEInvalidArg = 0x80070057u,
              kEUnexpected = 0x8000FFFFu;
constexpr u32 kStandardQueue = 1;  // MFASYNC_CALLBACK_QUEUE_STANDARD

// IMFWorkQueueServices(Ex) slots (mfidl.h).
enum : u32 {
    kBeginRegisterTopology = 3, kEndRegisterTopology, kBeginUnregisterTopology, kEndUnregisterTopology,
    kGetTopologyClass, kGetTopologyTaskId, kBeginRegisterPlatform, kEndRegisterPlatform, kBeginUnregisterPlatform,
    kEndUnregisterPlatform, kGetPlatformClass, kGetPlatformTaskId, kGetTopologyPriority, kBeginRegisterPlatformEx,
    kGetPlatformPriority,
};

void unimplemented_once(const char* what) {
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mf!IMFWorkQueueServices: %s\n", what);
}

}  // namespace

// ---------------------------------------------------------------------------
// IMFTopologyNodeAttributeEditor
// ---------------------------------------------------------------------------

std::optional<MfIface> MfAttributeEditorObject::query(const MfGuid& iid) const {
    // "MF_TOPONODE_ATTRIBUTE_EDITOR_SERVICE IMFAttributes -> 80004002".
    if (iid == IID_IMFTopologyNodeAttributeEditor) return MfIface::TopologyNodeAttributeEditor;
    return std::nullopt;
}

u64 MfAttributeEditorObject::call(MfIface iface, u32 slot, Marshaler& m) {
    if (iface != MfIface::TopologyNodeAttributeEditor || slot != 3) return kENotImpl;
    // UpdateNodeAttributes(TOPOID TopoId, DWORD cUpdates, MFTOPONODE_ATTRIBUTE_UPDATE* pUpdates).
    const u64 id = static_cast<u64>(mft_arg_i64(m, 1));
    const usize next = m.cpu_is_64bit() ? 2 : 3;
    auto s = m_session.lock();
    if (!s) return kMF_E_SHUTDOWN;
    return s->update_node_attributes(m, id, m.arg32(next), m.arg_ptr(next + 1));
}

// ---------------------------------------------------------------------------
// IMFWorkQueueServices(Ex)
// ---------------------------------------------------------------------------

std::optional<MfIface> MfWorkQueueServicesObject::query(const MfGuid& iid) const {
    // "MF_WORKQUEUE_SERVICES IMFWorkQueueServices / IMFWorkQueueServicesEx -> 00000000":
    // one cell answers both (Ex derives from the base interface).
    if (iid == IID_IMFWorkQueueServices || iid == IID_IMFWorkQueueServicesEx) return MfIface::WorkQueueServicesEx;
    return std::nullopt;
}

u64 MfWorkQueueServicesObject::call(MfIface iface, u32 slot, Marshaler& m) {
    if (iface != MfIface::WorkQueueServicesEx) return kENotImpl;
    auto s = m_session.lock();
    if (!s) return kMF_E_SHUTDOWN;
    MfWorkQueues& q = m_mgr.queues();
    bool has_topology = false, names_queue = false;
    switch (slot) {
        case kBeginRegisterTopology:
        case kBeginUnregisterTopology: {
            // "wq none RegisterTopologyWorkQueuesWithMMCSS Begin -> 8000ffff";
            // "wq running ... Begin -> 00000000", "result status -> 00000000".
            if (const u32 hr = s->topology_state(0, has_topology, names_queue); hr != kSOk) return hr;
            if (!has_topology) return kEUnexpected;
            // The registration applies the topology's MF_TOPONODE_WORKQUEUE_* attributes
            // to its work queues; a topology naming none has nothing to register.
            if (m.arg_ptr(1) == 0) return kSOk;  // "(NULL) -> 00000000" with a topology (none recorded otherwise)
            return q.put(m, kStandardQueue, 0, m.arg_ptr(1), m.arg_ptr(2));
        }
        case kEndRegisterTopology:
        case kEndUnregisterTopology:
        case kEndUnregisterPlatform:
            if (m.arg_ptr(1) == 0) return kEPointer;
            return slot == kEndUnregisterPlatform ? q.end_unregister_mmcss(m, m.arg_ptr(1))
                                                  : m_mgr.async().status_of(m, m.arg_ptr(1));
        case kGetTopologyClass:
        case kGetTopologyTaskId:
        case kGetTopologyPriority: {
            // "wq none / running GetTopologyWorkQueueMMCSSClass(0) before -> 80070057 cch=64",
            // "...TaskId(0) -> 80070057 unchanged", "...Priority(0) -> 80070057 unchanged",
            // also after the registration: no node of the topology names the queue.
            const u32 id = m.arg32(1);
            if (const u32 hr = s->topology_state(id, has_topology, names_queue); hr != kSOk) return hr;
            if (names_queue) unimplemented_once("MMCSS getters of a queue named by MF_TOPONODE_WORKQUEUE_ID");
            return kEInvalidArg;
        }
        case kBeginRegisterPlatform:
            // (dwPlatformWorkQueue, wszClass, dwTaskId, pCallback, pState): "Playback" -> task=nonzero.
            return q.begin_register_mmcss(m, m.arg32(1), m.arg_ptr(2), m.arg32(3), 0, m.arg_ptr(4), m.arg_ptr(5));
        case kBeginRegisterPlatformEx:
            // (..., lPriority, pCallback, pState): "Audio, 1" -> priority 1.
            return q.begin_register_mmcss(m, m.arg32(1), m.arg_ptr(2), m.arg32(3), static_cast<i32>(m.arg32(4)),
                                          m.arg_ptr(5), m.arg_ptr(6));
        case kEndRegisterPlatform:
            return q.end_register_mmcss(m, m.arg_ptr(1), m.arg_ptr(2));
        case kBeginUnregisterPlatform:
            return q.begin_unregister_mmcss(m, m.arg32(1), m.arg_ptr(2), m.arg_ptr(3));
        case kGetPlatformClass:
            // "GetPlaftormWorkQueueMMCSSClass after -> 00000000 cch=64 class=\"Playback\"".
            return q.mmcss_class(m, m.arg32(1), m.arg_ptr(2), m.arg_ptr(3));
        case kGetPlatformTaskId:
            // "before -> 80004005 unchanged", "(0x12345) -> c00d36ff unchanged".
            return q.mmcss_task_id(m, m.arg32(1), m.arg_ptr(2));
        case kGetPlatformPriority:
            return q.mmcss_priority(m, m.arg32(1), m.arg_ptr(2));
        default:
            return kENotImpl;
    }
}

// ---------------------------------------------------------------------------
// IMFLocalMFTRegistration
// ---------------------------------------------------------------------------

std::optional<MfIface> MfLocalMftRegistrationObject::query(const MfGuid& iid) const {
    if (iid == IID_IMFLocalMFTRegistration) return MfIface::LocalMFTRegistration;
    return std::nullopt;
}

u64 MfLocalMftRegistrationObject::call(MfIface iface, u32 slot, Marshaler& m) {
    if (iface != MfIface::LocalMFTRegistration || slot != 3) return kENotImpl;
    // RegisterMFTs(MFT_REGISTRATION_INFO* pMFTs, DWORD cMFTs): each entry as
    // MFTRegisterLocalByCLSID (Learn). MFT_REGISTRATION_INFO (mfidl.h):
    // CLSID clsid; GUID guidCategory; UINT32 uiFlags; LPCWSTR pszName;
    // DWORD cInTypes; MFT_REGISTER_TYPE_INFO* pInTypes; DWORD cOutTypes;
    // MFT_REGISTER_TYPE_INFO* pOutTypes (80 bytes on x64, 56 on x86).
    const GuestAddr list = m.arg_ptr(1);
    const u32 count = m.arg32(2);
    if (count != 0 && list == 0) return kEPointer;
    const bool is64 = m.cpu_is_64bit();
    const u32 stride = is64 ? 80 : 56;
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr at = list + static_cast<GuestAddr>(i) * stride;
        MfGuid clsid{}, category{};
        if (!MfAttributeStore::read_guid(m, at, clsid) || !MfAttributeStore::read_guid(m, at + 16, category))
            return kEPointer;
        const u32 flags = m.read_u32(at + 32).value_or(0);
        const auto ptr = [&](u32 off64, u32 off32) {
            return static_cast<GuestAddr>(m.read_ptr(at + (is64 ? off64 : off32)).value_or(0));
        };
        const GuestAddr name = ptr(40, 36);
        const u32 c_in = m.read_u32(at + (is64 ? 48 : 40)).value_or(0);
        const GuestAddr in = ptr(56, 44);
        const u32 c_out = m.read_u32(at + (is64 ? 64 : 48)).value_or(0);
        const GuestAddr out = ptr(72, 52);
        const u32 hr = m_mgr.transforms().register_local(m, 0, &clsid, category, name, flags, c_in, in, c_out, out);
        if (hr & 0x80000000u) return hr;
    }
    return kSOk;
}

}  // namespace vitreo::winapi::mf
