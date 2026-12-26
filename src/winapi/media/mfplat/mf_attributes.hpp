// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_attributes.hpp
/// @brief The Media Foundation platform state and its guest-visible attribute
/// objects: MFStartup/MFShutdown/MFLockPlatform bookkeeping, IMFAttributes
/// (MFCreateAttributes) and IMFMediaType (MFCreateMediaType).
///
/// Contract sources: Microsoft Learn (mfapi.h MFStartup/MFShutdown/MFTEnumEx,
/// mfobjects.h IMFAttributes::* and IMFMediaType::*), the Windows SDK
/// 10.0.26100 headers (vtable order, MF_VERSION, MF_E_* values, attribute
/// GUIDs) and tools/oracle_probe/mf_startup_probe.c recorded on Windows
/// (mf_startup_probe{64,32}.expected) for everything Learn leaves open:
/// which startup versions succeed, what a short buffer writes, the PROPVARIANT
/// types handed back, the empty item a rejected SetItem leaves behind, the
/// IsEqual flag combinations, and reference counts on stored IUnknowns.
///
/// Vitreo has no Media Foundation pipeline (no transforms, no sources, no
/// sinks): the platform starts up like a Windows with the Media Feature Pack
/// installed and no codecs registered, and the object stores below are real
/// because they are plain in-process data structures.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"
#include "winapi/media/mfplat/mf_handler_registry.hpp"
#include "winapi/media/mfplat/mf_async.hpp"
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_byte_stream.hpp"
#include "winapi/media/mfplat/mf_collection.hpp"
#include "winapi/media/mfplat/mf_descriptors.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/media/mfplat/mf_services.hpp"
#include "winapi/media/mfplat/mf_plugin_control.hpp"
#include "winapi/media/mfplat/mf_transform_enum.hpp"
#include "winapi/media/mfplat/mf_transform_registry.hpp"
#include "winapi/media/mfplat/mf_work_queues.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace vitreo::winapi::inline mfplat {

/// IMFMediaType (MFCreateMediaType): IMFAttributes + 5 slots.
class MfMediaTypeObject : public MfAttributeObject {
public:
    static constexpr MfKind kKind = MfKind::MediaType;
    explicit MfMediaTypeObject(MfRuntime& rt) : MfAttributeObject(rt) {}
    [[nodiscard]] bool is_kind(MfKind k) const override {
        return k == kKind || MfAttributeObject::is_kind(k);
    }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;

protected:
    [[nodiscard]] MfIface attribute_cell() const override { return MfIface::MediaType; }
};

/// IMFMediaType::IsEqual on two attribute sets: S_OK when every
/// MF_MEDIATYPE_EQUAL_* flag holds, S_FALSE otherwise, E_INVALIDARG with
/// flags 0 when either lacks MF_MT_MAJOR_TYPE (measured, mf_startup_probe).
[[nodiscard]] u32 mf_media_type_equal_flags(const std::vector<MfAttributeStore::Item>& ours,
                                            const std::vector<MfAttributeStore::Item>& theirs, u32& flags);

/// Media Foundation platform state; owner of every mfplat object.
class MfPlatManager {
public:
    /// Guest scratch for interface cells and vtables (after cabinet's 2 MiB
    /// at 0x5F800000; relocated by the registry when a guest holds it).
    static constexpr GuestAddr MFPLAT_SCRATCH_BASE = 0x5FC00000u;
    static constexpr u32       MFPLAT_SCRATCH_SIZE = 0x00100000u; // 1 MiB

    /// CoTaskMemAlloc / CoTaskMemFree in guest memory: GetItem, GetAllocated*
    /// and GetItemByIndex hand the caller buffers it frees with
    /// PropVariantClear / CoTaskMemFree, so they must come from ole32's task
    /// allocator rather than from this component's scratch.
    using TaskAlloc = std::function<GuestAddr(u64 size)>;
    using TaskFree  = std::function<void(GuestAddr address)>;
    /// Call slot @p slot of the guest COM object @p punk with @p args
    /// (args[0] is the interface pointer). Returns the guest's HRESULT.
    using GuestVtableCall = std::function<u32(Marshaler& m, GuestAddr punk,
                                              u32 slot, const u64* args,
                                              usize count)>;

    void set_thunk_registry(ThunkRegistry* thunks) noexcept { m_rt.table.set_thunk_registry(thunks); }
    void set_scratch_base(GuestAddr base) noexcept { m_rt.table.set_scratch(base, MFPLAT_SCRATCH_SIZE); }
    void set_task_allocator(TaskAlloc alloc, TaskFree free) {
        m_rt.services.task_alloc = std::move(alloc);
        m_rt.services.task_free = std::move(free);
    }
    void set_guest_vtable_call(GuestVtableCall call) { m_rt.services.vtable_call = std::move(call); }
    /// Every injected capability at once (the two setters above are a subset).
    void set_services(MfPlatServices services) { m_rt.services = std::move(services); }
    [[nodiscard]] MfPlatServices& services() noexcept { return m_rt.services; }
    [[nodiscard]] MfRuntime& runtime() noexcept { return m_rt; }
    [[nodiscard]] MfObjectTable& table() noexcept { return m_rt.table; }
    [[nodiscard]] MfBuffers& buffers() noexcept { return m_buffers; }
    [[nodiscard]] MfSamples& samples() noexcept { return m_samples; }
    [[nodiscard]] MfCollections& collections() noexcept { return m_collections; }
    [[nodiscard]] MfAsync& async() noexcept { return m_async; }
    [[nodiscard]] MfWorkQueues& queues() noexcept { return m_queues; }
    [[nodiscard]] MfEvents& events() noexcept { return m_events; }
    [[nodiscard]] MfDescriptors& descriptors() noexcept { return m_descriptors; }
    [[nodiscard]] class MfMediaTypeHelpers& types() noexcept { return *m_types; }
    [[nodiscard]] MfByteStreams& byte_streams() noexcept { return m_byte_streams; }
    [[nodiscard]] MfTransformRegistry& transforms() noexcept { return m_transforms; }
    [[nodiscard]] MfPluginControl& plugin_control() noexcept { return m_plugin_control; }
    [[nodiscard]] MfTransformEnum& transform_enum() noexcept { return m_transform_enum; }
    /// The DXGI device managers (staged, create_mfplat_dxgi_exports).
    [[nodiscard]] class MfDxgiManagers& dxgi() noexcept { return *m_dxgi; }
    /// The TOPOID counters and the topology graph lock.
    [[nodiscard]] MfSessionState& session_state() noexcept { return *m_session; }
    /// Local scheme / byte-stream handler registrations (staged,
    /// create_mfplat_source_exports).
    [[nodiscard]] MfHandlerRegistry& handlers() noexcept { return m_handlers; }

    /// Export name of the guest worker thunk (x86 stdcall 4: DWORD param).
    static constexpr const char* kWorkerThunk = "Vitreo_MfWorkQueue_Worker";

    MfPlatManager();
    ~MfPlatManager();
    MfPlatManager(const MfPlatManager&) = delete;
    MfPlatManager& operator=(const MfPlatManager&) = delete;

    [[nodiscard]] u32 get_service(Marshaler& m);

    // ---- platform (mfapi.h) ---------------------------------------------
    /// MFStartup(Version, dwFlags). Measured (mf_startup_probe.expected): a
    /// major version (high word) above MF_SDK_VERSION (2) is
    /// MF_E_BAD_STARTUP_VERSION; everything else, any flags, succeeds and
    /// counts one reference.
    [[nodiscard]] u32 startup(u32 version);
    /// MFShutdown(): releases one reference; S_OK even when none is held
    /// (measured), and objects stay usable afterwards (measured).
    [[nodiscard]] u32 shutdown();
    /// MFShutdown with the guest thread at hand: when it releases the last
    /// startup reference, the process-local transform registrations end
    /// (recorded mf_m2_registry_probe "local survives MFShutdown+MFStartup:
    /// factory-a=0 probe-a=0").
    [[nodiscard]] u32 shutdown(Marshaler& m);
    [[nodiscard]] u32 lock_platform();
    [[nodiscard]] u32 unlock_platform();
    [[nodiscard]] u32 startup_count() const noexcept { return m_startups.load(); }
    [[nodiscard]] u32 platform_locks() const noexcept { return m_locks.load(); }

    // ---- factories ------------------------------------------------------
    /// MFCreateAttributes / MFCreateMediaType: write the new interface
    /// pointer to @p out. E_POINTER for a null @p out (defensive: Windows
    /// documents no null case), E_OUTOFMEMORY when the scratch is exhausted.
    [[nodiscard]] u32 create_object(Marshaler& m, MfIface iface, GuestAddr out);
    /// Hand @p obj to the guest as its @p iface cell at @p out (the object
    /// keeps the reference it was made with). E_POINTER for a null @p out
    /// (nothing created), E_OUTOFMEMORY with *out = NULL when no cell.
    [[nodiscard]] u32 publish(Marshaler& m, std::shared_ptr<MfObject> obj, MfIface iface,
                              GuestAddr out);

    // ---- vtable dispatch ---------------------------------------------------
    [[nodiscard]] u64 dispatch(MfIface iface, u32 slot, Marshaler& m);
    [[nodiscard]] static u32 slot_count(MfIface iface) { return MfObjectTable::slot_count(iface); }
    /// stdcall bytes-to-pop for @p slot (x86), from the SDK prototypes.
    [[nodiscard]] static u32 slot_stdcall_bytes(MfIface iface, u32 slot) {
        return MfObjectTable::slot_stdcall_bytes(iface, slot);
    }
    [[nodiscard]] static std::string slot_thunk_name(MfIface iface, u32 slot) {
        return MfObjectTable::slot_thunk_name(iface, slot);
    }

    /// Objects alive (tests).
    [[nodiscard]] usize live_object_count() const { return m_rt.table.live_object_count(); }

    using Item = MfAttributeStore::Item;

private:
    /// IMFTrackedSample's last release: a result (object = the sample) for
    /// the allocator callback on the standard queue.
    [[nodiscard]] bool hand_to_allocator(Marshaler& m, GuestAddr sample, GuestAddr cb, GuestAddr state);
    MfRuntime m_rt;
    MfBuffers m_buffers{m_rt};
    MfSamples m_samples{m_rt, m_buffers,
                        [this](Marshaler& m, GuestAddr sample, GuestAddr cb, GuestAddr state) {
                            return hand_to_allocator(m, sample, cb, state);
                        }};
    MfCollections m_collections{m_rt};
    MfAsync m_async{m_rt, [this] { (void)lock_platform(); }, [this] { (void)unlock_platform(); }};
    MfWorkQueues m_queues{m_rt, m_async};
    MfEvents m_events{m_rt, m_async, m_queues};
    MfDescriptors m_descriptors{m_rt};
    MfByteStreams m_byte_streams{m_rt, m_async, m_queues};
    MfTransformRegistry m_transforms{m_rt};
    MfPluginControl m_plugin_control{m_rt};
    MfTransformEnum m_transform_enum{m_rt, m_transforms, m_plugin_control};
    MfHandlerRegistry m_handlers{m_rt};
    std::unique_ptr<class MfMediaTypeHelpers> m_types;
    std::unique_ptr<class MfDxgiManagers> m_dxgi;
    std::unique_ptr<MfSessionState> m_session;
    std::atomic<u32> m_startups{0};
    std::atomic<u32> m_locks{0};
};

/// Register the per-slot vtable thunks under mfplat.dll's export table.
void register_mf_object_thunks(DllExports& exports, MfPlatManager& mgr);

} // namespace vitreo::winapi::mfplat
