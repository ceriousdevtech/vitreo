// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_object_table.hpp
/// @brief The guest cells of every Media Foundation object mfplat.dll hands
/// out: one host object (MfObject) behind any number of interface cells, a
/// vtable per interface whose slots are the registered `Vitreo_<I>_<n>`
/// thunks, and COM identity/reference counting shared by all of them.
///
/// Contract sources: the Windows SDK 10.0.26100 headers (mfobjects.h,
/// mfidl.h, mediaobj.h, objidl.h, mftransform.h, strmif.h, propsys.h,
/// mfreadwrite.h, wmcodecdsp.h, unknwn.h, evr.h, evr9.h, dxva2api.h): interface ids and C vtable prototypes,
/// generated into mf_vtable_table.inc by tools/gen_mf_vtable_table.py; COM
/// rules from Learn "QueryInterface" / "Rules for Implementing
/// QueryInterface" (identity, single-inheritance prefix sharing, one
/// reference count per object as the MF platform objects keep).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"

#include <array>
#include <atomic>
#include <memory>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <vitreo/com_iids.hpp>
#include <vitreo/guid.hpp>

namespace vitreo::winapi::inline mfplat {

using MfGuid = vitreo::Guid;

[[nodiscard]] constexpr MfGuid mf_guid(u32 a, u16 b, u16 c, u8 d0, u8 d1, u8 d2, u8 d3,
                                       u8 d4, u8 d5, u8 d6, u8 d7) {
    return MfGuid{a, b, c, {d0, d1, d2, d3, d4, d5, d6, d7}};
}

/// IMarshal (objidl.h).
inline constexpr MfGuid kIidIMarshal = kIID_IMarshal;

/// Interfaces this component hands out; the value indexes the vtable table.
/// Slot counts (SDK C vtables): Attributes 33, MediaType 38, AsyncResult 8,
/// MediaEvent 37, MediaEventQueue 10, Collection 9, Sample 47,
/// TrackedSample 4, MediaBuffer 8, Buffer2D 10, Buffer2D2 12,
/// LegacyMediaBuffer (IMediaBuffer, mediaobj.h) 6, ByteStream 18,
/// Stream (IStream, objidl.h) 14, PresentationDescriptor 38,
/// StreamDescriptor 35, MediaTypeHandler 9, AudioMediaType 39,
/// VideoMediaType 40, GetService (IMFGetService, mfidl.h) 4, Activate
/// (IMFActivate, mfobjects.h) 36, PluginControl (IMFPluginControl2,
/// mfidl.h; answers IMFPluginControl too) 10, AsyncCallback
/// (IMFAsyncCallback, mfobjects.h; host-implemented callbacks) 5.
enum class MfIface : u32 {
    Attributes = 0,
    MediaType,
    AsyncResult,
    MediaEvent,
    MediaEventQueue,
    Collection,
    Sample,
    TrackedSample,
    MediaBuffer,
    Buffer2D,
    Buffer2D2,
    LegacyMediaBuffer,
    ByteStream,
    Stream,
    PresentationDescriptor,
    StreamDescriptor,
    MediaTypeHandler,
    AudioMediaType,
    VideoMediaType,
    GetService,
    Activate,
    PluginControl,
    AsyncCallback,
    // Decoder MFTs.
    Transform,
    CodecApi,
    QualityAdvise,
    QualityAdvise2,
    RealTimeClient,
    RealTimeClientEx,
    MediaObject,
    PropertyStore,
    // D3D11 half of the decode contract.
    DxgiDeviceManager,
    DxgiBuffer,
    VideoSampleAllocator,
    VideoSampleAllocatorEx,
    VideoSampleAllocatorCallback,
    // Sources, handlers, resolver, Source Reader and converters. Slot counts
    // from the SDK C vtables: SourceResolver 10, MediaSource 13,
    // MediaSourceEx 16 (answers IMFMediaSource), MediaStream 10, MediaStream2
    // 12 (answers IMFMediaStream), ByteStreamHandler 7, SchemeHandler 6,
    // RateSupport 6, RateControl 5, SeekInfo 4, SourceReader 13,
    // SourceReaderEx 17 (answers IMFSourceReader), ClassFactory
    // (IClassFactory, unknwn.h) 5, ReadWriteClassFactory 5,
    // VideoProcessorControl3 16 (answers IMFVideoProcessorControl and ...2 by
    // prefix sharing), WMResamplerProps 5, WMColorConvProps 5 (wmcodecdsp.h).
    SourceResolver,
    MediaSource,
    MediaSourceEx,
    MediaStream,
    MediaStream2,
    ByteStreamHandler,
    SchemeHandler,
    RateSupport,
    RateControl,
    SeekInfo,
    SourceReader,
    SourceReaderEx,
    ClassFactory,
    ReadWriteClassFactory,
    VideoProcessorControl3,
    WMResamplerProps,
    WMColorConvProps,
    // Media Session, topologies, topology loader, presentation clock, sinks,
    // SAR and EVR. Slot counts from the SDK C vtables (mfidl.h, evr.h,
    // evr9.h, dxva2api.h, propsys.h): MediaSession 17, Topology 43,
    // TopologyNode 49, TopoLoader 4, PresentationClock 16 (answers IMFClock
    // by prefix), PresentationTimeSource 9 (answers IMFClock), ClockStateSink
    // 8, Timer 5, Shutdown 5, MediaSink 12, StreamSink 13, MediaSinkPreroll
    // 4, SimpleAudioVolume 7, AudioStreamVolume 8, AudioPolicy 9,
    // VideoDisplayControl 19, VideoRenderer 4, VideoPresenter 10,
    // VideoDeviceID 4, TopologyServiceLookup 4, VideoMixerControl2 9 (answers
    // IMFVideoMixerControl), VideoPositionMapper 4, VideoMixerBitmap 7,
    // VideoProcessor 15, DesiredSample 6, TopologyNodeAttributeEditor 4,
    // QualityManager 9, WorkQueueServicesEx 18 (answers
    // IMFWorkQueueServices), LocalMFTRegistration 4, SequencerSource 8,
    // MediaSourceTopologyProvider 4, EvrVideoStreamControl 5,
    // D3D9DeviceManager 10, NamedPropertyStore 7, MediaEventGenerator 7,
    // MediaSourcePresentationProvider 4. evr.dll's D3D9 sample allocator
    // answers IMFVideoSampleAllocator with M4's VideoSampleAllocator cell
    // (same IID).
    MediaSession,
    Topology,
    TopologyNode,
    TopoLoader,
    PresentationClock,
    PresentationTimeSource,
    ClockStateSink,
    Timer,
    Shutdown,
    MediaSink,
    StreamSink,
    MediaSinkPreroll,
    SimpleAudioVolume,
    AudioStreamVolume,
    AudioPolicy,
    VideoDisplayControl,
    VideoRenderer,
    VideoPresenter,
    VideoDeviceID,
    TopologyServiceLookup,
    VideoMixerControl2,
    VideoPositionMapper,
    VideoMixerBitmap,
    VideoProcessor,
    DesiredSample,
    TopologyNodeAttributeEditor,
    QualityManager,
    WorkQueueServicesEx,
    LocalMFTRegistration,
    SequencerSource,
    MediaSourceTopologyProvider,
    EvrVideoStreamControl,
    D3D9DeviceManager,
    NamedPropertyStore,
    // IMFMediaEventGenerator 7 on its own (media sinks that are not their
    // own generator by prefix: the grabber, SAR and EVR media sinks).
    MediaEventGenerator,
    // IMFMediaSourcePresentationProvider (the sequencer source).
    MediaSourcePresentationProvider,
    // IUnknown alone, 3 slots (objects answering no other interface: the
    // sequencer's segment offset and presentation-context objects).
    Unknown,
    // Renderers: IPersist 4 (objidl.h; the renderer activates' GetClassID),
    // IMFTopologyServiceLookupClient 5 (evr.h; the default mixer and
    // presenter), IMediaEventSink 4 (strmif.h; the EVR's event sink a
    // presenter notifies).
    Persist,
    TopologyServiceLookupClient,
    MediaEventSink,
    // IEVRTrustedVideoPlugin 7 (evr.h; the default mixer and presenter).
    EvrTrustedVideoPlugin,
    // Inventory: mfobjects.h IMFMuxStreamAttributesManager 5,
    // IMFMuxStreamMediaTypeManager 9, IMFMuxStreamSampleManager 6.
    MuxStreamAttributesManager,
    MuxStreamMediaTypeManager,
    MuxStreamSampleManager,
    // IPersistStream 8 (objidl.h; the media extension activate).
    PersistStream,
    // MFCreatePropertiesFromMediaType: the Windows.Media.MediaProperties
    // objects and the Windows.Foundation interfaces they answer
    // (weakreference.h, winrt/windows.foundation.h,
    // winrt/windows.media.mediaproperties.h C vtables): IWeakReferenceSource 4,
    // IWeakReference 4, IPropertyValue 45, IMap<Guid, Object> 13,
    // IMapView<Guid, Object> 10, IIterable<IKeyValuePair<Guid, Object>> 7,
    // IIterator<...> 10, IKeyValuePair<Guid, Object> 8, IMediaRatio 10,
    // IMediaEncodingProperties 10, IVideoEncodingProperties 14, ...2 10, ...3
    // 7, ...4 7, ...5 7, IAudioEncodingProperties 14, ...2 7, ...3 7,
    // IAudioEncodingPropertiesWithFormatUserData 8,
    // IContainerEncodingProperties 6, ...2 7, IImageEncodingProperties 10, ...2
    // 7, ITimedMetadataEncodingProperties 9, IReference<T> 7,
    // IReferenceArray<T> 7.
    WeakReferenceSource,
    WeakReference,
    PropertyValue,
    WinrtMap,
    WinrtMapView,
    WinrtIterable,
    WinrtIterator,
    WinrtKeyValuePair,
    MediaRatio,
    MediaEncodingProperties,
    VideoEncodingProperties,
    VideoEncodingProperties2,
    VideoEncodingProperties3,
    VideoEncodingProperties4,
    VideoEncodingProperties5,
    AudioEncodingProperties,
    AudioEncodingProperties2,
    AudioEncodingProperties3,
    AudioEncodingPropertiesWithFormatUserData,
    ContainerEncodingProperties,
    ContainerEncodingProperties2,
    ImageEncodingProperties,
    ImageEncodingProperties2,
    TimedMetadataEncodingProperties,
    WinrtReference,
    WinrtReferenceArray,
    // The Windows.Media.MediaProperties activation factories
    // (RoGetActivationFactory): the static factory methods, the subtype names
    // and the profile ids (winrt/windows.media.mediaproperties.h), and
    // IActivationFactory 7 (activation.h).
    VideoEncodingPropertiesStatics,
    VideoEncodingPropertiesStatics2,
    VideoEncodingPropertiesStatics3,
    AudioEncodingPropertiesStatics,
    AudioEncodingPropertiesStatics2,
    ImageEncodingPropertiesStatics,
    ImageEncodingPropertiesStatics2,
    ImageEncodingPropertiesStatics3,
    TimedMetadataEncodingPropertiesStatics,
    MediaEncodingSubtypesStatics,
    MediaEncodingSubtypesStatics2,
    MediaEncodingSubtypesStatics3,
    MediaEncodingSubtypesStatics4,
    MediaEncodingSubtypesStatics5,
    MediaEncodingSubtypesStatics6,
    MediaEncodingSubtypesStatics7,
    H264ProfileIdsStatics,
    HevcProfileIdsStatics,
    Mpeg2ProfileIdsStatics,
    Vp9ProfileIdsStatics,
    Av1ProfileIdsStatics,
    ActivationFactory,
    Count,
};

inline constexpr usize kMfIfaceCount = static_cast<usize>(MfIface::Count);

/// Host class of an MfObject (the build has no RTTI): MfObjectTable::find_as<T>
/// accepts an object whose is_kind(T::kKind) is true, so a derived class
/// answers for its bases too.
enum class MfKind : u32 {
    Attributes, MediaType, Buffer, Buffer2D, LegacyBuffer, Sample, AsyncResult,
    MediaEvent, EventQueue, Collection, StreamDescriptor, MediaTypeHandler,
    PresentationDescriptor, ByteStream, Stream, Test, ByteStreamOp,
    Activate, PluginControl, HostCallback,
    Transform, VideoDecoder, AudioDecoder,
    DxgiManager, DxgiBuffer, SampleAllocator,
    MediaSource, MediaStream, ByteStreamHandler, SchemeHandler, SourceResolver,
    SourceReader, ClassFactory, Resampler, ColorConverter, VideoProcessor, ResolveOp,
    // M6.
    Topology, TopologyNode, TopoLoader, Clock, TimeSource, MediaSink, StreamSink,
    SampleGrabber, AudioRenderer, AudioVolume, MediaSession, EvrSink, EvrStreamSink,
    EvrMixer, EvrPresenter, QualityManager, SampleCopier, AggregateSource, SequencerSource,
    NamedPropertyStore, D3D9Manager, D3D9Sample, AggregateStream, AggregateStreamDescriptor,
    SequencerContext, SegmentOffset,
    // Evr.dll's buffer over a Direct3D 9 surface.
    D3D9SurfaceBuffer,
    // Inventory.
    MuxStreamManager, ExtensionActivate,
    // Inventory B: MFCreateDXSurfaceBuffer / MFCreateWICBitmapBuffer.
    ObjectBuffer,
    // MFCreatePropertiesFromMediaType: Windows.Media.MediaProperties.
    WinrtValue, WinrtPropertySet, WinrtMapView, WinrtIterator, WinrtKeyValuePair, MediaRatio,
    EncodingProperties, WeakReference,
    // The runtime classes' activation factories.
    WinrtFactory,
};

/// One host object behind one or more interface cells. The reference count
/// is the object's (COM allows per-interface counts; the MF platform
/// objects keep one, and the recorded AddRef/Release values are counted on
/// the object across interfaces).
class MfEventQueueObject;

class MfObject {
public:
    virtual ~MfObject() = default;

    /// The interface cell answering @p iid, or nullopt for E_NOINTERFACE.
    /// A base interface answers with its derived cell (single inheritance:
    /// IMFSample answers IMFAttributes with the IMFSample cell).
    /// IUnknown is answered by the table with the object's primary cell.
    [[nodiscard]] virtual std::optional<MfIface> query(const MfGuid& iid) const = 0;

    /// QueryInterface for an IID this object answers with ANOTHER object's
    /// interface (aggregating wrappers such as the DMO IMediaBuffer, whose
    /// IMFSample is the sample it was made for). Returns the HRESULT when it
    /// handled @p iid, nullopt to fall through to query().
    [[nodiscard]] virtual std::optional<u32> query_forward(Marshaler& m, const MfGuid& iid,
                                                           GuestAddr riid, GuestAddr out) {
        (void)m; (void)iid; (void)riid; (void)out;
        return std::nullopt;
    }

    /// Slot @p slot (>= 3) of the cell interface @p iface. Return value is
    /// the method's return register (an HRESULT for nearly every slot; a
    /// pointer for IMFAsyncResult::GetStateNoAddRef and friends).
    [[nodiscard]] virtual u64 call(MfIface iface, u32 slot, Marshaler& m) = 0;

    /// True for this class's MfKind and every base's.
    [[nodiscard]] virtual bool is_kind(MfKind kind) const { (void)kind; return false; }

    /// Guest bytes of the cell for @p iface (0: one pointer). The async
    /// result's cell is the MFASYNCRESULT structure.
    [[nodiscard]] virtual u32 cell_bytes(MfIface iface, bool is64) const {
        (void)iface; (void)is64;
        return 0;
    }

    /// Called when the count reaches 0, before any cell is freed. Return
    /// true when the object took a new reference and stays alive
    /// (IMFTrackedSample hands itself to its allocator).
    [[nodiscard]] virtual bool on_last_release(Marshaler& m) {
        (void)m;
        return false;
    }

    /// Called once after every cell is freed and outside the table lock:
    /// releases held guest interfaces and guest memory.
    virtual void on_final_release(Marshaler& m) { (void)m; }

    /// True for an object whose Windows counterpart answers IMarshal
    /// (decided): the table answers it with the free-threaded marshaler
    /// aggregated on the object (MfMarshalHooks).
    [[nodiscard]] virtual bool answers_marshal() const { return false; }

    /// The event queue behind a Vitreo IMFMediaEventGenerator that host
    /// consumers may listen to (MfEventQueueObject::set_host_listener; the
    /// Media Session over a Vitreo media sink), or null.
    [[nodiscard]] virtual std::shared_ptr<MfEventQueueObject> host_event_queue() const { return nullptr; }

    std::atomic<u32> refs{1};

private:
    friend class MfObjectTable;
    MfIface m_primary{MfIface::Attributes};
    GuestAddr m_ftm{0};  ///< the aggregated free-threaded marshaler's inner IUnknown (table mutex)
    GuestAddr m_outer{0};  ///< the controlling unknown when aggregated (set once at creation)
    GuestAddr m_inner{0};  ///< the non-delegating IUnknown cell when aggregated (table mutex)
    std::vector<std::pair<MfIface, GuestAddr>> m_cells;  // guarded by the table mutex
};

/// IMarshal on the MF objects that answer it (MfObject::answers_marshal):
/// Learn CoCreateFreeThreadedMarshaler, "the free-threaded marshaler ...
/// aggregated" with the object as the outer unknown; the object's
/// QueryInterface(IID_IMarshal) goes to the marshaler's inner unknown, which
/// is released at the object's final release. Unset @c create: IMarshal
/// refused (production until M7).
struct MfMarshalHooks {
    /// CoCreateFreeThreadedMarshaler(@p outer, &inner): the HRESULT.
    std::function<u32(Marshaler& m, GuestAddr outer, GuestAddr& inner)> create;
    /// IUnknown::QueryInterface / Release on the (guest) inner unknown.
    std::function<u32(Marshaler& m, GuestAddr punk, GuestAddr riid, GuestAddr out)> query;
    std::function<void(Marshaler& m, GuestAddr punk)> release;
};

/// IUnknown on an aggregated object's controlling unknown (any guest
/// interface: a Vitreo cell or a guest vtable). Learn "Aggregation": every
/// interface of an aggregated object except its inner IUnknown delegates
/// QueryInterface, AddRef and Release to the outer unknown.
struct MfOuterHooks {
    std::function<u32(Marshaler& m, GuestAddr punk, GuestAddr riid, GuestAddr out)> query;
    std::function<u32(Marshaler& m, GuestAddr punk)> add_ref;
    std::function<u32(Marshaler& m, GuestAddr punk)> release;
};

/// Guest cells, vtables and identity for every MfObject.
class MfObjectTable {
public:
    void set_marshal_hooks(MfMarshalHooks hooks) { m_marshal = std::move(hooks); }
    void set_outer_hooks(MfOuterHooks hooks) { m_outer_hooks = std::move(hooks); }
    void set_thunk_registry(ThunkRegistry* thunks) noexcept { m_thunks = thunks; }
    [[nodiscard]] ThunkRegistry* thunk_registry() const noexcept { return m_thunks; }
    void set_scratch(GuestAddr base, u32 size) noexcept;
    [[nodiscard]] GuestAddr scratch_base() const noexcept { return m_scratch_base; }

    /// Allocates the primary cell (vtable pointer at +0, the rest zero) for
    /// @p obj, which keeps the reference it was created with. 0 when the
    /// scratch is exhausted or the vtable thunks are not registered.
    [[nodiscard]] GuestAddr create(Marshaler& m, std::shared_ptr<MfObject> obj, MfIface iface);
    /// COM aggregation (Learn "Aggregation", IClassFactory::CreateInstance
    /// pUnkOuter): @p obj is made with @p outer as its controlling unknown.
    /// Returns its inner (non-delegating) IUnknown cell, which keeps the
    /// creation reference: that cell's QueryInterface answers the object's
    /// own interfaces (IUnknown with the inner cell itself) and its AddRef /
    /// Release count the object; every other cell of @p obj delegates the
    /// three IUnknown methods to @p outer (MfOuterHooks). 0 as create().
    [[nodiscard]] GuestAddr create_aggregated(Marshaler& m, std::shared_ptr<MfObject> obj, MfIface iface,
                                              GuestAddr outer);
    /// Cell for @p iface on an existing object (made on first request,
    /// then reused: COM identity of every interface pointer is stable).
    [[nodiscard]] GuestAddr cell_for(Marshaler& m, const std::shared_ptr<MfObject>& obj,
                                     MfIface iface);

    struct Entry {
        std::shared_ptr<MfObject> object;
        MfIface iface{MfIface::Attributes};
        bool inner{false};  ///< the aggregated object's non-delegating IUnknown
    };
    [[nodiscard]] std::optional<Entry> find(GuestAddr cell) const;
    template <class T>
    [[nodiscard]] std::shared_ptr<T> find_as(GuestAddr cell) const {
        auto e = find(cell);
        if (!e || !e->object->is_kind(T::kKind)) return nullptr;
        return std::static_pointer_cast<T>(e->object);
    }
    /// Primary cell of @p obj (0 when it has none any more).
    [[nodiscard]] GuestAddr primary_cell(const MfObject& obj) const;

    /// IUnknown::QueryInterface / AddRef / Release on cell @p self, as the
    /// host calls them: on the object itself, also for an aggregated object
    /// (host references keep the inner object alive and stay balanced;
    /// QueryInterface(IID_IUnknown) on the inner cell answers that cell).
    [[nodiscard]] u32 query_interface(Marshaler& m, GuestAddr self, GuestAddr riid, GuestAddr out);
    [[nodiscard]] u32 add_ref(GuestAddr self);
    [[nodiscard]] u32 release(Marshaler& m, GuestAddr self);
    /// IUnknown slot @p slot (0..2) as the guest calls it through @p self's
    /// vtable: delegated to the controlling unknown on every cell of an
    /// aggregated object but its inner IUnknown, else as above.
    [[nodiscard]] u64 guest_unknown(Marshaler& m, GuestAddr self, u32 slot);
    /// Release one reference on @p obj itself (a host-held reference).
    u32 release_object(Marshaler& m, const std::shared_ptr<MfObject>& obj);

    [[nodiscard]] usize live_object_count() const;

    [[nodiscard]] static u32 slot_count(MfIface iface);
    [[nodiscard]] static u32 slot_stdcall_bytes(MfIface iface, u32 slot);
    [[nodiscard]] static const char* slot_method_name(MfIface iface, u32 slot);
    [[nodiscard]] static std::string slot_thunk_name(MfIface iface, u32 slot);
    [[nodiscard]] static const char* interface_name(MfIface iface);
    [[nodiscard]] static const MfGuid& iid(MfIface iface);

private:
    [[nodiscard]] GuestAddr build_vtable_locked(Marshaler& m, MfIface iface);
    [[nodiscard]] GuestAddr alloc_cell_locked(Marshaler& m, u32 bytes);
    void free_cell_locked(GuestAddr cell, u32 bytes);
    [[nodiscard]] u32 cell_size(const MfObject& obj, MfIface iface, bool is64) const;
    [[nodiscard]] GuestAddr new_cell_locked(Marshaler& m, const std::shared_ptr<MfObject>& obj,
                                            MfIface iface);
    u32 drop(Marshaler& m, std::shared_ptr<MfObject> obj);
    [[nodiscard]] u32 query_marshal(Marshaler& m, const std::shared_ptr<MfObject>& obj, GuestAddr riid, GuestAddr out);
    MfMarshalHooks m_marshal;
    MfOuterHooks m_outer_hooks;

    ThunkRegistry* m_thunks{nullptr};
    mutable std::mutex m_mutex;
    std::unordered_map<GuestAddr, Entry> m_cells;
    std::unordered_map<u32, std::vector<GuestAddr>> m_free;  // by cell size
    std::unordered_map<GuestAddr, u32> m_cell_bytes;
    usize m_objects{0};
    GuestAddr m_scratch_base{0};
    GuestAddr m_scratch_end{0};
    GuestAddr m_next{0};
    std::array<GuestAddr, kMfIfaceCount> m_vtables{};
};

} // namespace vitreo::winapi::mfplat
