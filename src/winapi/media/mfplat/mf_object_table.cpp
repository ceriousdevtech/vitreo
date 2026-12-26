// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_object_table.hpp"

#include <algorithm>

namespace vitreo::winapi::inline mfplat {

namespace {

constexpr u32 kEPointer = 0x80004003u;
constexpr u32 kENoInterface = 0x80004002u;
constexpr u32 kSOk = 0;

struct SlotRow {
    MfIface iface;
    u32 slot;
    const char* name;
    u8 bytes;
};

#define MF_IID(i, a, b, c, d0, d1, d2, d3, d4, d5, d6, d7)
#define MF_VTBL(i, s, n, b) SlotRow{MfIface::i, s, n, b},
constexpr SlotRow kRows[] = {
#include "winapi/media/mfplat/mf_vtable_table.inc"
};
#undef MF_VTBL
#undef MF_IID

#define MF_IID(i, a, b, c, d0, d1, d2, d3, d4, d5, d6, d7) \
    {MfIface::i, mf_guid(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7)},
#define MF_VTBL(i, s, n, b)
constexpr std::pair<MfIface, MfGuid> kIids[] = {
#include "winapi/media/mfplat/mf_vtable_table.inc"
};
#undef MF_VTBL
#undef MF_IID

struct Tables {
    std::array<u32, kMfIfaceCount> count{};
    std::array<u32, kMfIfaceCount> first{};
    std::array<MfGuid, kMfIfaceCount> iid{};
};

const Tables& tables() {
    static const Tables t = [] {
        Tables r;
        for (u32 i = 0; i < std::size(kRows); ++i) {
            const auto idx = static_cast<usize>(kRows[i].iface);
            if (r.count[idx] == 0) r.first[idx] = i;
            ++r.count[idx];
        }
        for (const auto& [iface, g] : kIids) r.iid[static_cast<usize>(iface)] = g;
        return r;
    }();
    return t;
}

constexpr const char* kNames[kMfIfaceCount] = {
    "IMFAttributes", "IMFMediaType", "IMFAsyncResult", "IMFMediaEvent",
    "IMFMediaEventQueue", "IMFCollection", "IMFSample", "IMFTrackedSample",
    "IMFMediaBuffer", "IMF2DBuffer", "IMF2DBuffer2", "IMediaBuffer",
    "IMFByteStream", "IStream", "IMFPresentationDescriptor", "IMFStreamDescriptor",
    "IMFMediaTypeHandler", "IMFAudioMediaType", "IMFVideoMediaType", "IMFGetService",
    "IMFActivate", "IMFPluginControl2", "IMFAsyncCallback",
    "IMFTransform", "ICodecAPI", "IMFQualityAdvise", "IMFQualityAdvise2",
    "IMFRealTimeClient", "IMFRealTimeClientEx", "IMediaObject", "IPropertyStore",
    "IMFDXGIDeviceManager", "IMFDXGIBuffer", "IMFVideoSampleAllocator", "IMFVideoSampleAllocatorEx",
    "IMFVideoSampleAllocatorCallback",
    "IMFSourceResolver", "IMFMediaSource", "IMFMediaSourceEx", "IMFMediaStream", "IMFMediaStream2",
    "IMFByteStreamHandler", "IMFSchemeHandler", "IMFRateSupport", "IMFRateControl", "IMFSeekInfo",
    "IMFSourceReader", "IMFSourceReaderEx", "IClassFactory", "IMFReadWriteClassFactory",
    "IMFVideoProcessorControl3", "IWMResamplerProps", "IWMColorConvProps",
    "IMFMediaSession", "IMFTopology", "IMFTopologyNode", "IMFTopoLoader", "IMFPresentationClock",
    "IMFPresentationTimeSource", "IMFClockStateSink", "IMFTimer", "IMFShutdown", "IMFMediaSink",
    "IMFStreamSink", "IMFMediaSinkPreroll", "IMFSimpleAudioVolume", "IMFAudioStreamVolume",
    "IMFAudioPolicy", "IMFVideoDisplayControl", "IMFVideoRenderer", "IMFVideoPresenter",
    "IMFVideoDeviceID", "IMFTopologyServiceLookup", "IMFVideoMixerControl2", "IMFVideoPositionMapper",
    "IMFVideoMixerBitmap", "IMFVideoProcessor", "IMFDesiredSample", "IMFTopologyNodeAttributeEditor",
    "IMFQualityManager", "IMFWorkQueueServicesEx", "IMFLocalMFTRegistration", "IMFSequencerSource",
    "IMFMediaSourceTopologyProvider", "IEVRVideoStreamControl", "IDirect3DDeviceManager9",
    "INamedPropertyStore", "IMFMediaEventGenerator",
    "IMFMediaSourcePresentationProvider", "IUnknown",
    "IPersist", "IMFTopologyServiceLookupClient", "IMediaEventSink", "IEVRTrustedVideoPlugin",
    "IMFMuxStreamAttributesManager", "IMFMuxStreamMediaTypeManager", "IMFMuxStreamSampleManager",
    "IPersistStream",
    // Thunk names are guest-invisible; the WinRT ones use the ABI spellings.
    "IWeakReferenceSource", "IWeakReference", "IPropertyValue", "IMap_Guid_Object",
    "IMapView_Guid_Object", "IIterable_KeyValuePair_Guid_Object", "IIterator_KeyValuePair_Guid_Object",
    "IKeyValuePair_Guid_Object", "IMediaRatio", "IMediaEncodingProperties", "IVideoEncodingProperties",
    "IVideoEncodingProperties2", "IVideoEncodingProperties3", "IVideoEncodingProperties4",
    "IVideoEncodingProperties5", "IAudioEncodingProperties", "IAudioEncodingProperties2",
    "IAudioEncodingProperties3", "IAudioEncodingPropertiesWithFormatUserData",
    "IContainerEncodingProperties", "IContainerEncodingProperties2", "IImageEncodingProperties",
    "IImageEncodingProperties2", "ITimedMetadataEncodingProperties", "IReference", "IReferenceArray",
    "IVideoEncodingPropertiesStatics", "IVideoEncodingPropertiesStatics2", "IVideoEncodingPropertiesStatics3",
    "IAudioEncodingPropertiesStatics", "IAudioEncodingPropertiesStatics2", "IImageEncodingPropertiesStatics",
    "IImageEncodingPropertiesStatics2", "IImageEncodingPropertiesStatics3",
    "ITimedMetadataEncodingPropertiesStatics", "IMediaEncodingSubtypesStatics",
    "IMediaEncodingSubtypesStatics2", "IMediaEncodingSubtypesStatics3", "IMediaEncodingSubtypesStatics4",
    "IMediaEncodingSubtypesStatics5", "IMediaEncodingSubtypesStatics6", "IMediaEncodingSubtypesStatics7",
    "IH264ProfileIdsStatics", "IHevcProfileIdsStatics", "IMpeg2ProfileIdsStatics", "IVp9ProfileIdsStatics",
    "IAv1ProfileIdsStatics", "IActivationFactory",
};
// A fixed-size array zero-fills missing names: check the last one is set.
static_assert(kNames[kMfIfaceCount - 1] != nullptr, "every MfIface needs its interface name");

} // namespace

// ---------------------------------------------------------------------------
// Static slot tables
// ---------------------------------------------------------------------------

u32 MfObjectTable::slot_count(MfIface iface) {
    const auto idx = static_cast<usize>(iface);
    return idx < kMfIfaceCount ? tables().count[idx] : 0u;
}

u32 MfObjectTable::slot_stdcall_bytes(MfIface iface, u32 slot) {
    if (slot >= slot_count(iface)) return 0;
    return kRows[tables().first[static_cast<usize>(iface)] + slot].bytes;
}

const char* MfObjectTable::slot_method_name(MfIface iface, u32 slot) {
    if (slot >= slot_count(iface)) return "";
    return kRows[tables().first[static_cast<usize>(iface)] + slot].name;
}

const char* MfObjectTable::interface_name(MfIface iface) {
    const auto idx = static_cast<usize>(iface);
    return idx < kMfIfaceCount ? kNames[idx] : "";
}

std::string MfObjectTable::slot_thunk_name(MfIface iface, u32 slot) {
    return std::string("Vitreo_") + interface_name(iface) + "_" + std::to_string(slot);
}

const MfGuid& MfObjectTable::iid(MfIface iface) {
    return tables().iid[static_cast<usize>(iface)];
}

// ---------------------------------------------------------------------------
// Guest memory
// ---------------------------------------------------------------------------

void MfObjectTable::set_scratch(GuestAddr base, u32 size) noexcept {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_scratch_base = base;
    m_scratch_end = base + size;
    m_next = base;
    m_vtables.fill(0);
    m_free.clear();
}

GuestAddr MfObjectTable::build_vtable_locked(Marshaler& m, MfIface iface) {
    const auto idx = static_cast<usize>(iface);
    if (m_vtables[idx] != 0) return m_vtables[idx];
    if (m_thunks == nullptr || m_next == 0) return 0;
    const u32 count = slot_count(iface);
    const GuestAddr ptr = m.cpu_is_64bit() ? 8u : 4u;
    if (m_next + ptr * count > m_scratch_end) return 0;
    const GuestAddr vtable = m_next;
    for (u32 slot = 0; slot < count; ++slot) {
        auto addr = m_thunks->get_thunk_address("mfplat.dll", slot_thunk_name(iface, slot));
        if (addr.is_err() || addr.value() == 0) return 0;
        if (m.write_ptr(vtable + slot * ptr, addr.value()).is_err()) return 0;
    }
    m_next += ptr * count;
    m_vtables[idx] = vtable;
    return vtable;
}

GuestAddr MfObjectTable::alloc_cell_locked(Marshaler& m, u32 bytes) {
    (void)m;
    if (auto it = m_free.find(bytes); it != m_free.end() && !it->second.empty()) {
        const GuestAddr cell = it->second.back();
        it->second.pop_back();
        return cell;
    }
    if (m_next == 0 || m_next + bytes > m_scratch_end) return 0;
    const GuestAddr cell = m_next;
    m_next += bytes;
    return cell;
}

void MfObjectTable::free_cell_locked(GuestAddr cell, u32 bytes) {
    m_free[bytes].push_back(cell);
}

u32 MfObjectTable::cell_size(const MfObject& obj, MfIface iface, bool is64) const {
    const u32 want = obj.cell_bytes(iface, is64);
    const u32 ptr = is64 ? 8u : 4u;
    // 16-byte granules keep every cell (and the MFASYNCRESULT OVERLAPPED in
    // it) naturally aligned on both bitnesses.
    return (std::max(want, ptr) + 15u) & ~15u;
}

GuestAddr MfObjectTable::new_cell_locked(Marshaler& m, const std::shared_ptr<MfObject>& obj,
                                         MfIface iface) {
    const GuestAddr vtable = build_vtable_locked(m, iface);
    if (vtable == 0) return 0;
    const u32 bytes = cell_size(*obj, iface, m.cpu_is_64bit());
    const GuestAddr cell = alloc_cell_locked(m, bytes);
    if (cell == 0) return 0;
    std::vector<u8> zero(bytes, 0);
    if (m.memory().write_bytes(cell, zero.data(), zero.size()).is_err() ||
        m.write_ptr(cell, vtable).is_err()) {
        free_cell_locked(cell, bytes);
        return 0;
    }
    m_cells[cell] = Entry{obj, iface};
    m_cell_bytes[cell] = bytes;
    obj->m_cells.emplace_back(iface, cell);
    return cell;
}

GuestAddr MfObjectTable::create(Marshaler& m, std::shared_ptr<MfObject> obj, MfIface iface) {
    if (!obj) return 0;
    std::lock_guard<std::mutex> lock(m_mutex);
    obj->m_primary = iface;
    const GuestAddr cell = new_cell_locked(m, obj, iface);
    if (cell != 0) ++m_objects;
    return cell;
}

GuestAddr MfObjectTable::create_aggregated(Marshaler& m, std::shared_ptr<MfObject> obj, MfIface iface,
                                           GuestAddr outer) {
    // Without the hooks the delegating cells could not reach @p outer.
    if (!obj || outer == 0 || !m_outer_hooks.query || !m_outer_hooks.add_ref || !m_outer_hooks.release) return 0;
    std::lock_guard<std::mutex> lock(m_mutex);
    obj->m_primary = iface;
    obj->m_outer = outer;
    const GuestAddr cell = new_cell_locked(m, obj, iface);
    if (cell == 0) return 0;
    const auto undo_primary = [&] {
        m_cells.erase(cell);
        free_cell_locked(cell, m_cell_bytes[cell]);
        m_cell_bytes.erase(cell);
        obj->m_cells.clear();
    };
    // The inner IUnknown is a cell of its own, kept out of m_cells so that
    // cell_for(IUnknown) on an object answering IUnknown alone never hands
    // it out as a delegating interface.
    const GuestAddr vtable = build_vtable_locked(m, MfIface::Unknown);
    const u32 bytes = cell_size(*obj, MfIface::Unknown, m.cpu_is_64bit());
    const GuestAddr inner = vtable ? alloc_cell_locked(m, bytes) : 0;
    if (inner == 0) {
        undo_primary();
        return 0;
    }
    std::vector<u8> zero(bytes, 0);
    if (m.memory().write_bytes(inner, zero.data(), zero.size()).is_err() || m.write_ptr(inner, vtable).is_err()) {
        free_cell_locked(inner, bytes);
        undo_primary();
        return 0;
    }
    ++m_objects;
    m_cells[inner] = Entry{obj, MfIface::Unknown, true};
    m_cell_bytes[inner] = bytes;
    obj->m_inner = inner;
    return inner;
}

GuestAddr MfObjectTable::cell_for(Marshaler& m, const std::shared_ptr<MfObject>& obj,
                                  MfIface iface) {
    if (!obj) return 0;
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& [i, cell] : obj->m_cells) {
        if (i == iface) return cell;
    }
    if (obj->m_cells.empty()) return 0;  // already destroyed
    return new_cell_locked(m, obj, iface);
}

std::optional<MfObjectTable::Entry> MfObjectTable::find(GuestAddr cell) const {
    if (cell == 0) return std::nullopt;
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_cells.find(cell);
    if (it == m_cells.end()) return std::nullopt;
    return it->second;
}

GuestAddr MfObjectTable::primary_cell(const MfObject& obj) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& [i, cell] : obj.m_cells) {
        if (i == obj.m_primary) return cell;
    }
    return 0;
}

usize MfObjectTable::live_object_count() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_objects;
}

// ---------------------------------------------------------------------------
// IUnknown
// ---------------------------------------------------------------------------

u32 MfObjectTable::query_interface(Marshaler& m, GuestAddr self, GuestAddr riid, GuestAddr out) {
    auto e = find(self);
    if (!e) return kEPointer;
    if (out == 0) return kEPointer;
    if (riid == 0) return 0x80070057u;  // E_INVALIDARG
    auto g = m.read_struct<MfGuid>(riid);
    if (g.is_err()) return 0x80070057u;
    if (g.value() == kIidIMarshal && e->object->answers_marshal()) return query_marshal(m, e->object, riid, out);
    if (g.value() != kIID_IUnknown) {
        if (auto handled = e->object->query_forward(m, g.value(), riid, out)) return *handled;
    }
    if (e->inner && g.value() == kIID_IUnknown) {
        // Learn "Aggregation": the inner unknown answers IUnknown with itself.
        if (m.write_ptr(out, self).is_err()) return kEPointer;
        e->object->refs.fetch_add(1);
        return kSOk;
    }
    std::optional<MfIface> target;
    if (g.value() == kIID_IUnknown) {
        target = e->object->m_primary;
    } else {
        target = e->object->query(g.value());
    }
    if (!target) {
        (void)m.write_ptr(out, 0);
        return kENoInterface;
    }
    const GuestAddr cell = cell_for(m, e->object, *target);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return 0x8007000Eu;  // E_OUTOFMEMORY
    }
    if (m.write_ptr(out, cell).is_err()) return kEPointer;
    e->object->refs.fetch_add(1);
    return kSOk;
}

u32 MfObjectTable::query_marshal(Marshaler& m, const std::shared_ptr<MfObject>& obj, GuestAddr riid, GuestAddr out) {
    if (!m_marshal.create || !m_marshal.query) {
        (void)m.write_ptr(out, 0);
        return kENoInterface;
    }
    GuestAddr inner = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        inner = obj->m_ftm;
    }
    if (inner == 0) {
        // The outer unknown is the object's identity: its IUnknown cell, or
        // the controlling unknown of an aggregated object.
        const GuestAddr outer = obj->m_outer ? obj->m_outer : cell_for(m, obj, obj->m_primary);
        GuestAddr made = 0;
        const u32 hr = outer ? m_marshal.create(m, outer, made) : 0x8007000Eu;
        if ((hr & 0x80000000u) || made == 0) {
            (void)m.write_ptr(out, 0);
            return (hr & 0x80000000u) ? hr : kENoInterface;
        }
        GuestAddr spare = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (obj->m_ftm == 0) obj->m_ftm = made;
            else spare = made;  // another thread aggregated one first
            inner = obj->m_ftm;
        }
        if (spare && m_marshal.release) m_marshal.release(m, spare);
    }
    return m_marshal.query(m, inner, riid, out);
}

u32 MfObjectTable::add_ref(GuestAddr self) {
    auto e = find(self);
    if (!e) return 0;
    return e->object->refs.fetch_add(1) + 1;
}

u32 MfObjectTable::release(Marshaler& m, GuestAddr self) {
    auto e = find(self);
    if (!e) return 0;
    return drop(m, std::move(e->object));
}

u64 MfObjectTable::guest_unknown(Marshaler& m, GuestAddr self, u32 slot) {
    auto e = find(self);
    if (!e) return kEPointer;
    const GuestAddr outer = e->inner ? 0 : e->object->m_outer;
    if (outer != 0) {
        switch (slot) {
            case 0:
                if (m_outer_hooks.query) return m_outer_hooks.query(m, outer, m.arg_ptr(1), m.arg_ptr(2));
                break;
            case 1:
                if (m_outer_hooks.add_ref) return m_outer_hooks.add_ref(m, outer);
                break;
            case 2:
                if (m_outer_hooks.release) return m_outer_hooks.release(m, outer);
                break;
            default: return 0x80004001u;
        }
        // No hooks: the table cannot reach the outer unknown, so it never
        // creates an aggregated object (MfRuntime always sets them).
    }
    switch (slot) {
        case 0: return query_interface(m, self, m.arg_ptr(1), m.arg_ptr(2));
        case 1: return add_ref(self);
        case 2: return release(m, self);
        default: return 0x80004001u;  // E_NOTIMPL
    }
}

u32 MfObjectTable::release_object(Marshaler& m, const std::shared_ptr<MfObject>& obj) {
    if (!obj) return 0;
    return drop(m, obj);
}

u32 MfObjectTable::drop(Marshaler& m, std::shared_ptr<MfObject> obj) {
    u32 cur = obj->refs.load();
    for (;;) {
        if (cur == 0) return 0;  // over-release: already gone
        if (obj->refs.compare_exchange_weak(cur, cur - 1)) break;
    }
    if (cur - 1 != 0) return cur - 1;
    if (obj->on_last_release(m)) return obj->refs.load();
    GuestAddr ftm = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ftm = obj->m_ftm;
        obj->m_ftm = 0;
        for (const auto& [iface, cell] : obj->m_cells) {
            (void)iface;
            m_cells.erase(cell);
            auto b = m_cell_bytes.find(cell);
            if (b != m_cell_bytes.end()) {
                free_cell_locked(cell, b->second);
                m_cell_bytes.erase(b);
            }
        }
        obj->m_cells.clear();
        if (obj->m_inner != 0) {
            m_cells.erase(obj->m_inner);
            auto b = m_cell_bytes.find(obj->m_inner);
            if (b != m_cell_bytes.end()) {
                free_cell_locked(obj->m_inner, b->second);
                m_cell_bytes.erase(b);
            }
            obj->m_inner = 0;
        }
        if (m_objects != 0) --m_objects;
    }
    // The aggregated marshaler's inner unknown goes with its outer object
    // (Learn "Aggregation": the outer releases the inner at destruction).
    if (ftm && m_marshal.release) m_marshal.release(m, ftm);
    obj->on_final_release(m);
    return 0;
}

} // namespace vitreo::winapi::mfplat
