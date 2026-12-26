// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/media/mf/mf_topology.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_dxgi_manager.hpp"
#include "winapi/media/media_iids.hpp"

#include <cstdio>
#include <cstring>

namespace vitreo::winapi::inline mfplat {

namespace {

// SDK mfapi.h DEFINE_GUIDs the IMFMediaType methods read.
constexpr MfGuid MF_MT_MAJOR_TYPE = mf_guid(0x48eba18e, 0xf8c9, 0x4687, 0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f);
constexpr MfGuid MF_MT_SUBTYPE = mf_guid(0xf7e34c9a, 0x42e8, 0x4714, 0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5);
constexpr MfGuid MF_MT_ALL_SAMPLES_INDEPENDENT = mf_guid(0xc9173739, 0x5e56, 0x461c, 0xb7, 0x13, 0x46, 0xfb, 0x99, 0x5c, 0xb9, 0x5f);
constexpr MfGuid MF_MT_USER_DATA = mf_guid(0xb6bc765f, 0x4c3b, 0x40a4, 0xbd, 0x51, 0x25, 0x35, 0xb6, 0x6f, 0xe0, 0x9d);
constexpr MfGuid MF_MT_FRAME_RATE_RANGE_MIN = mf_guid(0xd2e7558c, 0xdc1f, 0x403f, 0x9a, 0x72, 0xd2, 0x8b, 0xb1, 0xeb, 0x3b, 0x5e);
constexpr MfGuid MF_MT_FRAME_RATE_RANGE_MAX = mf_guid(0xe3371d41, 0xb4cf, 0x4a05, 0xbd, 0x4e, 0x20, 0xb8, 0x8b, 0xb2, 0xc4, 0xd6);

// HRESULTs (winerror.h, mferror.h).
constexpr u32 S_OK_HR = 0x00000000u;
constexpr u32 S_FALSE_HR = 0x00000001u;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 MF_E_ATTRIBUTENOTFOUND_HR = 0xC00D36E6u;
constexpr u32 MF_E_INVALIDTYPE_HR = 0xC00D36BDu;
constexpr u32 MF_E_BAD_STARTUP_VERSION_HR = 0xC00D36E3u;
constexpr u32 MF_E_UNSUPPORTED_REPRESENTATION_HR = 0xC00D36B7u;

constexpr u32 MF_SDK_VERSION = 2; // SDK mfapi.h (WINVER >= Win7)

// IMFMediaType::IsEqual flags (mfobjects.h).
constexpr u32 MF_MEDIATYPE_EQUAL_MAJOR_TYPES = 0x1;
constexpr u32 MF_MEDIATYPE_EQUAL_FORMAT_TYPES = 0x2;
constexpr u32 MF_MEDIATYPE_EQUAL_FORMAT_DATA = 0x4;
constexpr u32 MF_MEDIATYPE_EQUAL_FORMAT_USER_DATA = 0x8;

using Item = MfAttributeStore::Item;

/// Media type attributes IsEqual's FORMAT_DATA comparison skips (Learn).
[[nodiscard]] bool excluded_from_format_data(const MfGuid& key) {
    return key == MF_MT_USER_DATA || key == MF_MT_FRAME_RATE_RANGE_MIN ||
           key == MF_MT_FRAME_RATE_RANGE_MAX;
}

[[nodiscard]] const Item* find_in(const std::vector<Item>& items, const MfGuid& key) {
    for (const auto& it : items) {
        if (it.key == key) return &it;
    }
    return nullptr;
}

[[nodiscard]] bool contains_equal(const std::vector<Item>& items, const Item& it) {
    const Item* o = find_in(items, it.key);
    return o != nullptr && MfAttributeStore::items_equal(*o, it);
}

void unimplemented_once(std::atomic<bool>& flag, const char* api, const char* why) {
    if (flag.exchange(true)) return;
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mfplat!%s: %s\n", api, why);
}

} // namespace

// ---------------------------------------------------------------------------
// Platform state
// ---------------------------------------------------------------------------

MfPlatManager::~MfPlatManager() = default;

MfPlatManager::MfPlatManager()
    : m_types(std::make_unique<MfMediaTypeHelpers>(m_rt)), m_dxgi(std::make_unique<MfDxgiManagers>(m_rt)),
      m_session(std::make_unique<MfSessionState>()) {
    m_queues.set_worker_entry([this]() -> GuestAddr {
        ThunkRegistry* thunks = m_rt.table.thunk_registry();
        if (thunks == nullptr) return 0;
        auto addr = thunks->get_thunk_address("mfplat.dll", kWorkerThunk, /*include_internal=*/true);
        return addr.is_ok() ? addr.value() : 0;
    });
}

bool MfPlatManager::hand_to_allocator(Marshaler& m, GuestAddr sample, GuestAddr cb, GuestAddr state) {
    // Learn IMFTrackedSample; recorded "on final release: ... thread=different
    // ... sample_ref=2": the callback runs on a work-queue thread.
    const GuestAddr result = m_async.new_result(m, sample, cb, state);
    if (result == 0) return false;
    return (m_queues.put_owned(m, MfWorkQueues::kStandard, 0, result) & 0x80000000u) == 0;
}

u32 MfPlatManager::startup(u32 version) {
    if ((version >> 16) > MF_SDK_VERSION) return MF_E_BAD_STARTUP_VERSION_HR;
    m_startups.fetch_add(1);
    return S_OK_HR;
}

u32 MfPlatManager::shutdown() {
    u32 expected = m_startups.load();
    while (expected != 0 &&
           !m_startups.compare_exchange_weak(expected, expected - 1)) {
    }
    return S_OK_HR;
}

u32 MfPlatManager::shutdown(Marshaler& m) {
    u32 expected = m_startups.load();
    while (expected != 0 &&
           !m_startups.compare_exchange_weak(expected, expected - 1)) {
    }
    if (expected == 1) {
        m_transforms.clear_local(m);
        // Recorded "after restart resolve vitreoprobe:x -> c00d36c3 ...
        // calls=0" and "activate refs after restart: bytestream=0 scheme=0".
        m_handlers.drop_locals(m);
    }
    return S_OK_HR;
}

u32 MfPlatManager::lock_platform() {
    m_locks.fetch_add(1);
    return S_OK_HR;
}

u32 MfPlatManager::unlock_platform() {
    u32 expected = m_locks.load();
    while (expected != 0 &&
           !m_locks.compare_exchange_weak(expected, expected - 1)) {
    }
    return S_OK_HR;
}

// ---------------------------------------------------------------------------
// Factories and dispatch
// ---------------------------------------------------------------------------

u32 MfPlatManager::publish(Marshaler& m, std::shared_ptr<MfObject> obj, MfIface iface,
                           GuestAddr out) {
    if (out == 0) return E_POINTER_HR;
    const GuestAddr cell = m_rt.table.create(m, std::move(obj), iface);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_HR;
    }
    if (m.write_ptr(out, cell).is_err()) {
        (void)m_rt.table.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 MfPlatManager::create_object(Marshaler& m, MfIface iface, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;
    std::shared_ptr<MfObject> obj;
    if (iface == MfIface::MediaType) {
        obj = std::make_shared<MfMediaTypeObject>(m_rt);
    } else if (iface == MfIface::Attributes) {
        obj = std::make_shared<MfAttributeObject>(m_rt);
    } else {
        return E_INVALIDARG_HR;
    }
    return publish(m, std::move(obj), iface, out);
}

u64 MfPlatManager::dispatch(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    const GuestAddr self = m.arg_ptr(0);
    auto e = m_rt.table.find(self);
    if (!e) return E_POINTER_HR; // not an object this component handed out
    if (slot < 3) return m_rt.table.guest_unknown(m, self, slot);
    return e->object->call(e->iface, slot, m);
}

u32 mf_media_type_equal_flags(const std::vector<MfAttributeStore::Item>& ours,
                              const std::vector<MfAttributeStore::Item>& theirs, u32& flags) {
    flags = 0;
    const Item* ours_major = find_in(ours, MF_MT_MAJOR_TYPE);
    const Item* their_major = find_in(theirs, MF_MT_MAJOR_TYPE);
    if (ours_major == nullptr || their_major == nullptr) return E_INVALIDARG_HR;  // measured: flags zeroed
    if (MfAttributeStore::items_equal(*ours_major, *their_major)) flags |= MF_MEDIATYPE_EQUAL_MAJOR_TYPES;
    const auto same_or_both_absent = [&](const MfGuid& key) {
        const Item* a = find_in(ours, key);
        const Item* b = find_in(theirs, key);
        return (a == nullptr && b == nullptr) ||
               (a != nullptr && b != nullptr && MfAttributeStore::items_equal(*a, *b));
    };
    if (same_or_both_absent(MF_MT_SUBTYPE)) flags |= MF_MEDIATYPE_EQUAL_FORMAT_TYPES;
    if (same_or_both_absent(MF_MT_USER_DATA)) flags |= MF_MEDIATYPE_EQUAL_FORMAT_USER_DATA;
    // FORMAT_DATA: the type with fewer (non-excluded) attributes is a
    // value-equal subset of the other.
    const auto counted = [](const std::vector<Item>& s) {
        usize n = 0;
        for (const auto& it : s) if (!excluded_from_format_data(it.key)) ++n;
        return n;
    };
    const bool ours_smaller = counted(ours) <= counted(theirs);
    const std::vector<Item>& smaller = ours_smaller ? ours : theirs;
    const std::vector<Item>& larger = ours_smaller ? theirs : ours;
    bool subset = true;
    for (const auto& it : smaller) {
        if (excluded_from_format_data(it.key)) continue;
        if (!contains_equal(larger, it)) { subset = false; break; }
    }
    if (subset) flags |= MF_MEDIATYPE_EQUAL_FORMAT_DATA;
    return flags == (MF_MEDIATYPE_EQUAL_MAJOR_TYPES | MF_MEDIATYPE_EQUAL_FORMAT_TYPES |
                     MF_MEDIATYPE_EQUAL_FORMAT_DATA | MF_MEDIATYPE_EQUAL_FORMAT_USER_DATA)
               ? S_OK_HR : S_FALSE_HR;
}

// ---------------------------------------------------------------------------
// IMFMediaType
// ---------------------------------------------------------------------------

std::optional<MfIface> MfMediaTypeObject::query(const MfGuid& iid) const {
    if (iid == MfObjectTable::iid(MfIface::Attributes) ||
        iid == MfObjectTable::iid(MfIface::MediaType)) {
        return MfIface::MediaType;
    }
    return std::nullopt;
}

u64 MfMediaTypeObject::call(MfIface iface, u32 slot, Marshaler& m) {
    if (slot < 33) return attrs.dispatch(slot, m);
    (void)iface;
    const bool is64 = m.cpu_is_64bit();
    switch (slot) {
        case 33: { // GetMajorType(GUID*)
            const auto major = attrs.get(MF_MT_MAJOR_TYPE);
            if (!major) return MF_E_ATTRIBUTENOTFOUND_HR;
            if (major->vt != kVtClsid) return MF_E_INVALIDTYPE_HR;
            return MfAttributeStore::write_guid(m, m.arg_ptr(1), major->guid) ? S_OK_HR : E_POINTER_HR;
        }
        case 34: { // IsCompressedFormat(BOOL*): FALSE iff MF_MT_ALL_SAMPLES_INDEPENDENT is TRUE
            const auto independent = attrs.get_u32(MF_MT_ALL_SAMPLES_INDEPENDENT);
            const bool compressed = !(independent && *independent != 0);
            return m.write_u32(m.arg_ptr(1), compressed ? 1u : 0u).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 35: { // IsEqual(IMFMediaType*, DWORD* pdwFlags)
            const GuestAddr other_ptr = m.arg_ptr(1);
            const GuestAddr pflags = m.arg_ptr(2);
            if (other_ptr == 0 || pflags == 0) return E_POINTER_HR;
            auto other = m_rt.table.find_as<MfAttributeObject>(other_ptr);
            std::vector<Item> theirs;
            if (other) {
                theirs = other->attrs.items();
            } else if (!m_rt.staged_contracts) {
                // Live path while the gate is off keeps today's refusal.
                static std::atomic<bool> once{false};
                unimplemented_once(once, "IMFMediaType::IsEqual",
                                   "pIMediaType is not a Vitreo media type (staged until M7)");
                return E_NOTIMPL_HR;
            } else {
                // A guest-implemented IMFMediaType: read through its vtable.
                u32 rhr = S_OK_HR;
                auto snapshot = MfAttributeStore::read_any(m_rt, m, other_ptr, rhr);
                if (!snapshot) return rhr;
                theirs = std::move(*snapshot);
            }
            u32 flags_out = 0;
            const u32 hr = mf_media_type_equal_flags(attrs.items(), theirs, flags_out);
            if (m.write_u32(pflags, flags_out).is_err()) return E_POINTER_HR;
            return hr;
        }
        case 36: { // GetRepresentation(GUID guidRepresentation, LPVOID* ppv)
            // GUID by value: one pointer slot on x64, four stack slots on x86.
            // Measured: *ppv is left untouched on the failure.
            if (m_rt.staged_contracts) {
                usize i = 1;
                const MfGuid rep = mf_read_guid_arg(m, i);
                return mf_get_representation(m_rt, m, attrs.items(), rep, m.arg_ptr(i), 0);
            }
            (void)m.arg_ptr(is64 ? 2 : 5);
            static std::atomic<bool> once{false};
            unimplemented_once(once, "IMFMediaType::GetRepresentation",
                               "AM_MEDIA_TYPE / FORMAT_* representations are not built");
            return MF_E_UNSUPPORTED_REPRESENTATION_HR;
        }
        case 37: { // FreeRepresentation(GUID, LPVOID)
            if (m_rt.staged_contracts) {
                usize i = 1;
                const MfGuid rep = mf_read_guid_arg(m, i);
                return mf_free_representation(m_rt, m, rep, m.arg_ptr(i));
            }
            // Live path: nothing was ever handed out.
            static std::atomic<bool> once{false};
            unimplemented_once(once, "IMFMediaType::FreeRepresentation",
                               "no representation was produced by GetRepresentation");
            return MF_E_UNSUPPORTED_REPRESENTATION_HR;
        }
        default:
            return E_NOTIMPL_HR;
    }
}

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------

namespace {

void mfplat_worker_thunk(Marshaler& m, MfPlatManager& mgr) { m.set_return(mgr.queues().worker_main(m, m.arg32(0))); }

constexpr ExportRow<MfPlatManager> kMfWorkerExports[] = {
    internal_row<MfPlatManager, mfplat_worker_thunk>(MfPlatManager::kWorkerThunk, 0, 4),
};

} // namespace

void register_mf_object_thunks(DllExports& exports, MfPlatManager& mgr) {
    // The guest worker threads' entry point (guest-invisible name, like the
    // per-slot thunks): DWORD WINAPI worker(LPVOID param).
    // Internal: a runtime target only, absent from the guest's export lookup
    // (GetProcAddress cannot find a name Windows' mfplat.dll does not have).
    append_rows(exports, kMfWorkerExports, mgr);
    for (u32 i = 0; i < static_cast<u32>(MfIface::Count); ++i) {
        const auto iface = static_cast<MfIface>(i);
        const u32 count = MfObjectTable::slot_count(iface);
        for (u32 slot = 0; slot < count; ++slot) {
            exports.entries.push_back(ExportEntry{
                MfObjectTable::slot_thunk_name(iface, slot), 0,
                [&mgr, iface, slot](Marshaler& m) {
                    m.set_return(mgr.dispatch(iface, slot, m));
                },
                static_cast<u16>(MfObjectTable::slot_stdcall_bytes(iface, slot))});
        }
    }
}

// MFGetService (Learn): QueryInterface the object for IMFGetService and call
// IMFGetService::GetService(guidService, riid, ppvObject). The temporary
// interface reference belongs to this wrapper; the service output belongs to
// its caller. Works on Vitreo's own cells and on guest-implemented objects.
u32 MfPlatManager::get_service(Marshaler& m) {
    const GuestAddr object = m.arg_ptr(0);
    if (!object) return E_POINTER_HR;
    constexpr MfGuid iid = kIID_IMFGetService;
    const GuestAddr scratch = m_rt.task_alloc(24);
    if (!scratch) return E_OUTOFMEMORY_HR;
    const GuestAddr result = scratch + 16;
    if (m.write_struct<MfGuid>(scratch, iid).is_err() || m.write_ptr(result, 0).is_err()) {
        m_rt.task_free(scratch);
        return E_OUTOFMEMORY_HR;
    }
    const u32 status = m_rt.query(m, object, scratch, result);
    const auto service = m.read_ptr(result);
    m_rt.task_free(scratch);
    if (status & 0x80000000u) return status;
    if (!service.is_ok() || !service.value()) return E_POINTER_HR;
    const GuestAddr svc = static_cast<GuestAddr>(service.value());
    // Slot 3 is IMFGetService::GetService; Vitreo's own cells are called
    // through their vtables like any guest object.
    const u64 args[] = {svc, m.arg_ptr(1), m.arg_ptr(2), m.arg_ptr(3)};
    const u32 hr = m_rt.call(m, svc, 3, args, 4);
    (void)m_rt.release(m, svc);
    return hr;
}

} // namespace vitreo::winapi::mfplat
