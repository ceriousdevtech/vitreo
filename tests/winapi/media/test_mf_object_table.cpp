// The Media Foundation object table. Slot counts and x86 stdcall bytes are
// checked against the SDK 10.0.26100 C vtable prototypes (mfobjects.h,
// mfidl.h, mediaobj.h, objidl.h), summed by hand here from the header
// parameter lists: `this` + every parameter (pointer/DWORD/enum 4,
// LONGLONG/QWORD/(U)LARGE_INTEGER 8, GUID by value 16).
#include "mf_platform_fixture.hpp"
#include "winapi/media/mfplat/mf_dxgi_guids.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

TEST(MfObjectTable, SlotCountsMatchSdk) {
    const std::pair<MfIface, u32> expected[] = {
        {MfIface::Attributes, 33}, {MfIface::MediaType, 38}, {MfIface::AsyncResult, 8},
        {MfIface::MediaEvent, 37}, {MfIface::MediaEventQueue, 10}, {MfIface::Collection, 9},
        {MfIface::Sample, 47}, {MfIface::TrackedSample, 4}, {MfIface::MediaBuffer, 8},
        {MfIface::Buffer2D, 10}, {MfIface::Buffer2D2, 12}, {MfIface::LegacyMediaBuffer, 6},
        {MfIface::ByteStream, 18}, {MfIface::Stream, 14},
        {MfIface::PresentationDescriptor, 38}, {MfIface::StreamDescriptor, 35},
        {MfIface::MediaTypeHandler, 9}, {MfIface::AudioMediaType, 39},
        {MfIface::VideoMediaType, 40}, {MfIface::GetService, 4},
        {MfIface::Activate, 36}, {MfIface::PluginControl, 10}, {MfIface::AsyncCallback, 5},
        // M3.
        {MfIface::Transform, 26}, {MfIface::CodecApi, 18}, {MfIface::QualityAdvise, 8},
        {MfIface::QualityAdvise2, 9}, {MfIface::RealTimeClient, 6}, {MfIface::RealTimeClientEx, 6},
        {MfIface::MediaObject, 24}, {MfIface::PropertyStore, 8},
        // (mfobjects.h / mfidl.h).
        {MfIface::DxgiDeviceManager, 10}, {MfIface::DxgiBuffer, 7}, {MfIface::VideoSampleAllocator, 7},
        {MfIface::VideoSampleAllocatorEx, 8}, {MfIface::VideoSampleAllocatorCallback, 5},
        // (mfidl.h, mfreadwrite.h, unknwn.h, wmcodecdsp.h).
        {MfIface::SourceResolver, 10}, {MfIface::MediaSource, 13}, {MfIface::MediaSourceEx, 16},
        {MfIface::MediaStream, 10}, {MfIface::MediaStream2, 12}, {MfIface::ByteStreamHandler, 7},
        {MfIface::SchemeHandler, 6}, {MfIface::RateSupport, 6}, {MfIface::RateControl, 5},
        {MfIface::SeekInfo, 4}, {MfIface::SourceReader, 13}, {MfIface::SourceReaderEx, 17},
        {MfIface::ClassFactory, 5}, {MfIface::ReadWriteClassFactory, 5}, {MfIface::VideoProcessorControl3, 16},
        {MfIface::WMResamplerProps, 5}, {MfIface::WMColorConvProps, 5},
        // (mfidl.h, evr.h, evr9.h, dxva2api.h, propsys.h).
        {MfIface::MediaSession, 17}, {MfIface::Topology, 43}, {MfIface::TopologyNode, 49},
        {MfIface::TopoLoader, 4}, {MfIface::PresentationClock, 16}, {MfIface::PresentationTimeSource, 9},
        {MfIface::ClockStateSink, 8}, {MfIface::Timer, 5}, {MfIface::Shutdown, 5}, {MfIface::MediaSink, 12},
        {MfIface::StreamSink, 13}, {MfIface::MediaSinkPreroll, 4}, {MfIface::SimpleAudioVolume, 7},
        {MfIface::AudioStreamVolume, 8}, {MfIface::AudioPolicy, 9}, {MfIface::VideoDisplayControl, 19},
        {MfIface::VideoRenderer, 4}, {MfIface::VideoPresenter, 10}, {MfIface::VideoDeviceID, 4},
        {MfIface::TopologyServiceLookup, 4}, {MfIface::VideoMixerControl2, 9},
        {MfIface::VideoPositionMapper, 4}, {MfIface::VideoMixerBitmap, 7}, {MfIface::VideoProcessor, 15},
        {MfIface::DesiredSample, 6}, {MfIface::TopologyNodeAttributeEditor, 4}, {MfIface::QualityManager, 9},
        {MfIface::WorkQueueServicesEx, 18}, {MfIface::LocalMFTRegistration, 4}, {MfIface::SequencerSource, 8},
        {MfIface::MediaSourceTopologyProvider, 4}, {MfIface::EvrVideoStreamControl, 5},
        {MfIface::D3D9DeviceManager, 10}, {MfIface::NamedPropertyStore, 7}, {MfIface::MediaEventGenerator, 7},
        {MfIface::MediaSourcePresentationProvider, 4}, {MfIface::Unknown, 3},
        // objidl.h IPersist, evr.h IMFTopologyServiceLookupClient, strmif.h IMediaEventSink.
        {MfIface::Persist, 4}, {MfIface::TopologyServiceLookupClient, 5}, {MfIface::MediaEventSink, 4},
        // evr.h IEVRTrustedVideoPlugin.
        {MfIface::EvrTrustedVideoPlugin, 7},
        // mfobjects.h IMFMuxStream{Attributes,MediaType,Sample}Manager, objidl.h IPersistStream.
        {MfIface::MuxStreamAttributesManager, 5}, {MfIface::MuxStreamMediaTypeManager, 9},
        {MfIface::MuxStreamSampleManager, 6}, {MfIface::PersistStream, 8},
        // MFCreatePropertiesFromMediaType (weakreference.h, winrt/windows.foundation.h,
        // winrt/windows.media.mediaproperties.h; IReference<T> / IReferenceArray<T> per Learn).
        {MfIface::WeakReferenceSource, 4}, {MfIface::WeakReference, 4}, {MfIface::PropertyValue, 45},
        {MfIface::WinrtMap, 13}, {MfIface::WinrtMapView, 10}, {MfIface::WinrtIterable, 7},
        {MfIface::WinrtIterator, 10}, {MfIface::WinrtKeyValuePair, 8}, {MfIface::MediaRatio, 10},
        {MfIface::MediaEncodingProperties, 10}, {MfIface::VideoEncodingProperties, 14},
        {MfIface::VideoEncodingProperties2, 10}, {MfIface::VideoEncodingProperties3, 7},
        {MfIface::VideoEncodingProperties4, 7}, {MfIface::VideoEncodingProperties5, 7},
        {MfIface::AudioEncodingProperties, 14}, {MfIface::AudioEncodingProperties2, 7},
        {MfIface::AudioEncodingProperties3, 7}, {MfIface::AudioEncodingPropertiesWithFormatUserData, 8},
        {MfIface::ContainerEncodingProperties, 6}, {MfIface::ContainerEncodingProperties2, 7},
        {MfIface::ImageEncodingProperties, 10}, {MfIface::ImageEncodingProperties2, 7},
        {MfIface::TimedMetadataEncodingProperties, 9}, {MfIface::WinrtReference, 7},
        {MfIface::WinrtReferenceArray, 7},
        // The runtime classes' activation factories (winrt/windows.media.mediaproperties.h
        // statics: IInspectable + their methods; activation.h IActivationFactory).
        {MfIface::VideoEncodingPropertiesStatics, 9}, {MfIface::VideoEncodingPropertiesStatics2, 7},
        {MfIface::VideoEncodingPropertiesStatics3, 8}, {MfIface::AudioEncodingPropertiesStatics, 11},
        {MfIface::AudioEncodingPropertiesStatics2, 8}, {MfIface::ImageEncodingPropertiesStatics, 9},
        {MfIface::ImageEncodingPropertiesStatics2, 8}, {MfIface::ImageEncodingPropertiesStatics3, 7},
        {MfIface::TimedMetadataEncodingPropertiesStatics, 10}, {MfIface::MediaEncodingSubtypesStatics, 46},
        {MfIface::MediaEncodingSubtypesStatics2, 10}, {MfIface::MediaEncodingSubtypesStatics3, 8},
        {MfIface::MediaEncodingSubtypesStatics4, 7}, {MfIface::MediaEncodingSubtypesStatics5, 7},
        {MfIface::MediaEncodingSubtypesStatics6, 10}, {MfIface::MediaEncodingSubtypesStatics7, 7},
        {MfIface::H264ProfileIdsStatics, 16}, {MfIface::HevcProfileIdsStatics, 28},
        {MfIface::Mpeg2ProfileIdsStatics, 11}, {MfIface::Vp9ProfileIdsStatics, 9},
        {MfIface::Av1ProfileIdsStatics, 18}, {MfIface::ActivationFactory, 7},
    };
    ASSERT_EQ(std::size(expected), kMfIfaceCount);
    for (const auto& [iface, count] : expected) {
        EXPECT_EQ(MfObjectTable::slot_count(iface), count) << MfObjectTable::interface_name(iface);
        // Every interface starts with IUnknown.
        EXPECT_STREQ(MfObjectTable::slot_method_name(iface, 0), "QueryInterface");
        EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(iface, 0), 12u);
        EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(iface, 1), 4u);
        EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(iface, 2), 4u);
    }
    // Derived interfaces share the base prefix.
    for (MfIface d : {MfIface::MediaType, MfIface::Sample, MfIface::MediaEvent,
                      MfIface::PresentationDescriptor, MfIface::StreamDescriptor,
                      MfIface::AudioMediaType, MfIface::VideoMediaType, MfIface::Activate}) {
        for (u32 s = 0; s < 33; ++s) {
            EXPECT_STREQ(MfObjectTable::slot_method_name(d, s),
                         MfObjectTable::slot_method_name(MfIface::Attributes, s));
        }
    }
    for (u32 s = 0; s < 10; ++s) {
        EXPECT_STREQ(MfObjectTable::slot_method_name(MfIface::Buffer2D2, s),
                     MfObjectTable::slot_method_name(MfIface::Buffer2D, s));
    }
}

// The five D3D11-half interfaces, slot by slot from the SDK 10.0.26100 C vtables
// (mfobjects.h IMFDXGIDeviceManagerVtbl / IMFDXGIBufferVtbl, mfidl.h
// IMFVideoSampleAllocator(Ex|Callback)Vtbl).
TEST(MfObjectTableM4, SlotsAndStdcallBytesFromTheHeaders) {
    struct R { MfIface i; u32 slot; const char* name; u32 bytes; };
    const R rows[] = {
        {MfIface::DxgiDeviceManager, 3, "CloseDeviceHandle", 8},   // this, HANDLE
        {MfIface::DxgiDeviceManager, 4, "GetVideoService", 16},    // this, HANDLE, REFIID, void**
        {MfIface::DxgiDeviceManager, 5, "LockDevice", 20},         // this, HANDLE, REFIID, void**, BOOL
        {MfIface::DxgiDeviceManager, 6, "OpenDeviceHandle", 8},    // this, HANDLE*
        {MfIface::DxgiDeviceManager, 7, "ResetDevice", 12},        // this, IUnknown*, UINT
        {MfIface::DxgiDeviceManager, 8, "TestDevice", 8},          // this, HANDLE
        {MfIface::DxgiDeviceManager, 9, "UnlockDevice", 12},       // this, HANDLE, BOOL
        {MfIface::DxgiBuffer, 3, "GetResource", 12},               // this, REFIID, LPVOID*
        {MfIface::DxgiBuffer, 4, "GetSubresourceIndex", 8},        // this, UINT*
        {MfIface::DxgiBuffer, 5, "GetUnknown", 16},                // this, REFIID, REFIID, LPVOID*
        {MfIface::DxgiBuffer, 6, "SetUnknown", 12},                // this, REFIID, IUnknown*
        {MfIface::VideoSampleAllocator, 3, "SetDirectXManager", 8},
        {MfIface::VideoSampleAllocator, 4, "UninitializeSampleAllocator", 4},
        {MfIface::VideoSampleAllocator, 5, "InitializeSampleAllocator", 12},  // this, DWORD, IMFMediaType*
        {MfIface::VideoSampleAllocator, 6, "AllocateSample", 8},
        {MfIface::VideoSampleAllocatorEx, 7, "InitializeSampleAllocatorEx", 20},  // this, DWORD, DWORD, IMFAttributes*, IMFMediaType*
        {MfIface::VideoSampleAllocatorCallback, 3, "SetCallback", 8},
        {MfIface::VideoSampleAllocatorCallback, 4, "GetFreeSampleCount", 8},
    };
    for (const R& r : rows) {
        EXPECT_STREQ(MfObjectTable::slot_method_name(r.i, r.slot), r.name);
        EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(r.i, r.slot), r.bytes) << r.name;
    }
    // IMFVideoSampleAllocatorEx : IMFVideoSampleAllocator shares slots 0-6.
    for (u32 s = 0; s < 7; ++s) {
        EXPECT_STREQ(MfObjectTable::slot_method_name(MfIface::VideoSampleAllocatorEx, s),
                     MfObjectTable::slot_method_name(MfIface::VideoSampleAllocator, s));
    }
    // IIDs (MIDL_INTERFACE): the cell's IID and the constants header agree.
    EXPECT_EQ(mfdxgi::kIidIMFDXGIDeviceManager.data1, 0xEB533D5Du);
    EXPECT_EQ(mfdxgi::kIidIMFVideoSampleAllocatorEx.data1, 0x545B3A48u);
    EXPECT_EQ(mfdxgi::kIidIMFVideoSampleAllocatorCallback.data1, 0x992388B4u);
    EXPECT_EQ(mfdxgi::kIidIMFVideoSampleAllocatorNotify.data1, 0xA792CDBEu);
    EXPECT_EQ(mfdxgi::kIidIMFVideoSampleAllocatorNotifyEx.data1, 0x3978AA1Au);
    EXPECT_EQ(MfObjectTable::iid(MfIface::DxgiDeviceManager), mfdxgi::kIidIMFDXGIDeviceManager);
    EXPECT_EQ(MfObjectTable::iid(MfIface::DxgiBuffer), mfdxgi::kIidIMFDXGIBuffer);
    EXPECT_EQ(MfObjectTable::iid(MfIface::VideoSampleAllocator), mfdxgi::kIidIMFVideoSampleAllocator);
    EXPECT_EQ(MfObjectTable::iid(MfIface::VideoSampleAllocatorEx), mfdxgi::kIidIMFVideoSampleAllocatorEx);
    EXPECT_EQ(MfObjectTable::iid(MfIface::VideoSampleAllocatorCallback),
              mfdxgi::kIidIMFVideoSampleAllocatorCallback);
}

TEST(MfObjectTableM5, SlotCountsFromTheHeaders) {
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::SourceResolver), 10u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::MediaSource), 13u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::MediaSourceEx), 16u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::MediaStream), 10u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::MediaStream2), 12u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::ByteStreamHandler), 7u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::SchemeHandler), 6u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::RateSupport), 6u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::RateControl), 5u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::SeekInfo), 4u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::SourceReader), 13u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::SourceReaderEx), 17u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::ClassFactory), 5u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::ReadWriteClassFactory), 5u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::VideoProcessorControl3), 16u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::WMResamplerProps), 5u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::WMColorConvProps), 5u);
    // Derived interfaces share their base's slots (single inheritance).
    struct P { MfIface derived, base; u32 shared; };
    const P prefixes[] = {
        {MfIface::MediaSourceEx, MfIface::MediaSource, 13}, {MfIface::MediaStream2, MfIface::MediaStream, 10},
        {MfIface::SourceReaderEx, MfIface::SourceReader, 13},
    };
    for (const P& p : prefixes)
        for (u32 s = 0; s < p.shared; ++s)
            EXPECT_STREQ(MfObjectTable::slot_method_name(p.derived, s), MfObjectTable::slot_method_name(p.base, s));
}

TEST(MfObjectTableM5, StdcallBytesFromTheHeaders) {
    struct R { MfIface i; u32 slot; const char* name; u32 bytes; };
    const R rows[] = {
        // ReadSample(this, DWORD, DWORD, DWORD*, DWORD*, LONGLONG*, IMFSample**)
        {MfIface::SourceReaderEx, 9, "ReadSample", 28},
        // SetCurrentPosition(this, REFGUID, REFPROPVARIANT)
        {MfIface::SourceReader, 8, "SetCurrentPosition", 12},
        // Start(this, IMFPresentationDescriptor*, const GUID*, const PROPVARIANT*)
        {MfIface::MediaSource, 9, "Start", 16},
        // QueueEvent(this, MediaEventType, REFGUID, HRESULT, const PROPVARIANT*)
        {MfIface::MediaSource, 6, "QueueEvent", 20},
        {MfIface::MediaStream, 9, "RequestSample", 8},
        // BeginCreateObjectFromByteStream(this, IMFByteStream*, LPCWSTR, DWORD, IPropertyStore*, IUnknown**,
        // IMFAsyncCallback*, IUnknown*)
        {MfIface::SourceResolver, 7, "BeginCreateObjectFromByteStream", 32},
        {MfIface::ByteStreamHandler, 6, "GetMaxNumberOfBytesRequiredForResolution", 8},
        // IsRateSupported(this, BOOL, float, float*)
        {MfIface::RateSupport, 5, "IsRateSupported", 16},
        // SetRate(this, BOOL, float)
        {MfIface::RateControl, 3, "SetRate", 12},
        // GetNearestKeyFrames(this, const GUID*, const PROPVARIANT*, PROPVARIANT*, PROPVARIANT*)
        {MfIface::SeekInfo, 3, "GetNearestKeyFrames", 20},
        // SetSphericalVideoProperties(this, float x5)
        {MfIface::VideoProcessorControl3, 14, "SetSphericalVideoProperties", 24},
        {MfIface::ClassFactory, 3, "CreateInstance", 16},
        {MfIface::ClassFactory, 4, "LockServer", 8},
        // CreateInstanceFromURL(this, REFCLSID, LPCWSTR, IMFAttributes*, REFIID, LPVOID*)
        {MfIface::ReadWriteClassFactory, 3, "CreateInstanceFromURL", 24},
        {MfIface::WMResamplerProps, 3, "SetHalfFilterLength", 8},
        // SetFullCroppingParam(this, LONG x6)
        {MfIface::WMColorConvProps, 4, "SetFullCroppingParam", 28},
    };
    for (const R& r : rows) {
        EXPECT_STREQ(MfObjectTable::slot_method_name(r.i, r.slot), r.name);
        EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(r.i, r.slot), r.bytes) << r.name;
    }
    // IIDs (MIDL_INTERFACE) as the plan's inventory quotes them; the cell's IID
    // and the constants header agree.
    EXPECT_EQ(mfsrc::kIidIMFSourceResolver.data1, 0xFBE5A32Du);
    EXPECT_EQ(mfsrc::kIidIMFMediaSource.data1, 0x279A808Du);
    EXPECT_EQ(mfsrc::kIidIMFSourceReader.data1, 0x70AE66F2u);
    EXPECT_EQ(mfsrc::kIidIMFSourceReaderCallback.data1, 0xDEEC8D99u);
    EXPECT_EQ(mfsrc::kIidIClassFactory, mf_guid(1, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46));
    EXPECT_EQ(mfsrc::kClsidMFSourceResolver.data1, 0x90EAB60Fu);
    EXPECT_EQ(mfsrc::kClsidCResamplerMediaObject, mft::CLSID_CResamplerMediaObject);
    EXPECT_EQ(mfsrc::kClsidCColorConvertDMO, mft::CLSID_CColorConvertDMO);
    EXPECT_EQ(mfsrc::MF_RATE_CONTROL_SERVICE.data1, 0x866FA297u);
    EXPECT_EQ(mfsrc::kMeSourceStarted, 201u);
    EXPECT_EQ(mfsrc::kReaderFirstVideoStream, 0xFFFFFFFCu);
    EXPECT_EQ(mfsrc::kMfEUnsupportedByteStreamType, 0xC00D36C4u);
    EXPECT_EQ(mfsrc::kHrFileNotFound, 0x80070002u);
    EXPECT_EQ(mfsrc::MFPKEY_WMRESAMP_FILTERQUALITY.pid, 1u);
    struct I { MfIface i; const MfGuid& g; };
    const I ids[] = {
        {MfIface::SourceResolver, mfsrc::kIidIMFSourceResolver}, {MfIface::MediaSource, mfsrc::kIidIMFMediaSource},
        {MfIface::MediaSourceEx, mfsrc::kIidIMFMediaSourceEx}, {MfIface::MediaStream, mfsrc::kIidIMFMediaStream},
        {MfIface::MediaStream2, mfsrc::kIidIMFMediaStream2},
        {MfIface::ByteStreamHandler, mfsrc::kIidIMFByteStreamHandler},
        {MfIface::SchemeHandler, mfsrc::kIidIMFSchemeHandler}, {MfIface::RateSupport, mfsrc::kIidIMFRateSupport},
        {MfIface::RateControl, mfsrc::kIidIMFRateControl}, {MfIface::SeekInfo, mfsrc::kIidIMFSeekInfo},
        {MfIface::SourceReader, mfsrc::kIidIMFSourceReader}, {MfIface::SourceReaderEx, mfsrc::kIidIMFSourceReaderEx},
        {MfIface::ClassFactory, mfsrc::kIidIClassFactory},
        {MfIface::ReadWriteClassFactory, mfsrc::kIidIMFReadWriteClassFactory},
        {MfIface::VideoProcessorControl3, mfsrc::kIidIMFVideoProcessorControl3},
        {MfIface::WMResamplerProps, mfsrc::kIidIWMResamplerProps},
        {MfIface::WMColorConvProps, mfsrc::kIidIWMColorConvProps},
    };
    for (const I& x : ids) EXPECT_EQ(MfObjectTable::iid(x.i), x.g) << MfObjectTable::interface_name(x.i);
}

TEST(MfObjectTable, StdcallBytesMatchSdkPrototypes) {
    struct R { MfIface i; u32 slot; const char* name; u32 bytes; };
    const R rows[] = {
        // IMFSample (mfobjects.h), every own slot.
        {MfIface::Sample, 33, "GetSampleFlags", 8}, {MfIface::Sample, 34, "SetSampleFlags", 8},
        {MfIface::Sample, 35, "GetSampleTime", 8}, {MfIface::Sample, 36, "SetSampleTime", 12},
        {MfIface::Sample, 37, "GetSampleDuration", 8}, {MfIface::Sample, 38, "SetSampleDuration", 12},
        {MfIface::Sample, 39, "GetBufferCount", 8}, {MfIface::Sample, 40, "GetBufferByIndex", 12},
        {MfIface::Sample, 41, "ConvertToContiguousBuffer", 8}, {MfIface::Sample, 42, "AddBuffer", 8},
        {MfIface::Sample, 43, "RemoveBufferByIndex", 8}, {MfIface::Sample, 44, "RemoveAllBuffers", 4},
        {MfIface::Sample, 45, "GetTotalLength", 8}, {MfIface::Sample, 46, "CopyToBuffer", 8},
        // IMFByteStream (mfobjects.h), every own slot.
        {MfIface::ByteStream, 3, "GetCapabilities", 8}, {MfIface::ByteStream, 4, "GetLength", 8},
        {MfIface::ByteStream, 5, "SetLength", 12}, {MfIface::ByteStream, 6, "GetCurrentPosition", 8},
        {MfIface::ByteStream, 7, "SetCurrentPosition", 12}, {MfIface::ByteStream, 8, "IsEndOfStream", 8},
        {MfIface::ByteStream, 9, "Read", 16}, {MfIface::ByteStream, 10, "BeginRead", 20},
        {MfIface::ByteStream, 11, "EndRead", 12}, {MfIface::ByteStream, 12, "Write", 16},
        {MfIface::ByteStream, 13, "BeginWrite", 20}, {MfIface::ByteStream, 14, "EndWrite", 12},
        {MfIface::ByteStream, 15, "Seek", 24}, {MfIface::ByteStream, 16, "Flush", 4},
        {MfIface::ByteStream, 17, "Close", 4},
        // IMF2DBuffer2 (mfobjects.h), every slot past IUnknown.
        {MfIface::Buffer2D2, 3, "Lock2D", 12}, {MfIface::Buffer2D2, 4, "Unlock2D", 4},
        {MfIface::Buffer2D2, 5, "GetScanline0AndPitch", 12}, {MfIface::Buffer2D2, 6, "IsContiguousFormat", 8},
        {MfIface::Buffer2D2, 7, "GetContiguousLength", 8}, {MfIface::Buffer2D2, 8, "ContiguousCopyTo", 12},
        {MfIface::Buffer2D2, 9, "ContiguousCopyFrom", 12}, {MfIface::Buffer2D2, 10, "Lock2DSize", 24},
        {MfIface::Buffer2D2, 11, "Copy2DTo", 8},
        // Spot rows elsewhere.
        {MfIface::MediaEventQueue, 7, "QueueEventParamVar", 20},
        {MfIface::AsyncResult, 7, "GetStateNoAddRef", 4},
        {MfIface::PresentationDescriptor, 35, "SelectStream", 8},
        {MfIface::Stream, 5, "Seek", 20}, {MfIface::Stream, 6, "SetSize", 12},
        {MfIface::Stream, 7, "CopyTo", 24}, {MfIface::Stream, 10, "LockRegion", 24},
        {MfIface::VideoMediaType, 39, "GetVideoRepresentation", 28},
        {MfIface::AudioMediaType, 38, "GetAudioFormat", 4},
        {MfIface::MediaType, 36, "GetRepresentation", 24},
        {MfIface::Attributes, 22, "SetUINT64", 16}, {MfIface::Attributes, 23, "SetDouble", 16},
    };
    for (const R& r : rows) {
        EXPECT_STREQ(MfObjectTable::slot_method_name(r.i, r.slot), r.name)
            << MfObjectTable::interface_name(r.i) << " " << r.slot;
        EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(r.i, r.slot), r.bytes)
            << MfObjectTable::interface_name(r.i) << "::" << r.name;
    }
}

TEST(MfObjectTable, IidsMatchSdk) {
    // MIDL_INTERFACE ids (mfobjects.h, mfidl.h, mediaobj.h, objidl.h).
    EXPECT_EQ(MfObjectTable::iid(MfIface::Sample),
              mf_guid(0xc40a00f2, 0xb93a, 0x4d80, 0xae, 0x8c, 0x5a, 0x1c, 0x63, 0x4f, 0x58, 0xe4));
    EXPECT_EQ(MfObjectTable::iid(MfIface::MediaBuffer),
              mf_guid(0x045fa593, 0x8799, 0x42b8, 0xbc, 0x8d, 0x89, 0x68, 0xc6, 0x45, 0x35, 0x07));
    EXPECT_EQ(MfObjectTable::iid(MfIface::Stream),
              mf_guid(0x0000000c, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46));
    EXPECT_EQ(MfObjectTable::iid(MfIface::LegacyMediaBuffer),
              mf_guid(0x59eff8b9, 0x938c, 0x4a26, 0x82, 0xf2, 0x95, 0xcb, 0x84, 0xcd, 0xc8, 0x37));
    for (usize i = 0; i < kMfIfaceCount; ++i) {
        EXPECT_NE(MfObjectTable::iid(static_cast<MfIface>(i)), MfGuid{}) << i;
    }
}

/// A host object for the table tests: answers IMFSample and its base
/// IMFAttributes with the Sample cell, IMFMediaBuffer with its own cell.
class TestObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::Test;
    explicit TestObject(u32 cell_bytes = 0, int* finals = nullptr)
        : m_cell_bytes(cell_bytes), m_finals(finals) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        if (iid == MfObjectTable::iid(MfIface::Sample) ||
            iid == MfObjectTable::iid(MfIface::Attributes)) return MfIface::Sample;
        if (iid == MfObjectTable::iid(MfIface::MediaBuffer)) return MfIface::MediaBuffer;
        return std::nullopt;
    }
    [[nodiscard]] u64 call(MfIface, u32, Marshaler&) override { return E_NOTIMPL_HR; }
    [[nodiscard]] u32 cell_bytes(MfIface iface, bool) const override {
        return iface == MfIface::Sample ? m_cell_bytes : 0u;
    }
    void on_final_release(Marshaler&) override { if (m_finals) ++*m_finals; }

private:
    u32 m_cell_bytes;
    int* m_finals;
};

class MfObjectTableP : public MfPlatformFixture {};

TEST_P(MfObjectTableP, InheritedIidSharesCell) {
    auto obj = std::make_shared<TestObject>();
    const GuestAddr cell = mgr.table().create(marshaler, obj, MfIface::Sample);
    ASSERT_NE(cell, 0u);
    auto [h1, p1] = qi(MfIface::Sample, cell, MfObjectTable::iid(MfIface::Attributes));
    EXPECT_EQ(h1, S_OK_HR);
    EXPECT_EQ(p1, cell);
    auto [h2, p2] = qi(MfIface::Sample, cell, kIID_IUnknown);
    EXPECT_EQ(h2, S_OK_HR);
    EXPECT_EQ(p2, cell);
    auto [h3, p3] = qi(MfIface::Sample, cell, MfObjectTable::iid(MfIface::ByteStream));
    EXPECT_EQ(h3, E_NOINTERFACE_HR);
    EXPECT_EQ(p3, 0u);
    EXPECT_EQ(obj->refs.load(), 3u);
    EXPECT_EQ(release(MfIface::Sample, cell), 2u);
    EXPECT_EQ(release(MfIface::Sample, cell), 1u);
    EXPECT_EQ(release(MfIface::Sample, cell), 0u);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfObjectTableP, SecondInterfaceGetsOwnCellReusedOnRequery) {
    auto obj = std::make_shared<TestObject>();
    const GuestAddr cell = mgr.table().create(marshaler, obj, MfIface::Sample);
    auto [h1, b1] = qi(MfIface::Sample, cell, MfObjectTable::iid(MfIface::MediaBuffer));
    ASSERT_EQ(h1, S_OK_HR);
    EXPECT_NE(b1, cell);
    // The buffer cell's vtable is IMFMediaBuffer's and its IUnknown is the
    // object's identity (the primary cell).
    auto [h2, b2] = qi(MfIface::MediaBuffer, b1, MfObjectTable::iid(MfIface::MediaBuffer));
    EXPECT_EQ(h2, S_OK_HR);
    EXPECT_EQ(b2, b1);
    auto [h3, u] = qi(MfIface::MediaBuffer, b1, kIID_IUnknown);
    EXPECT_EQ(h3, S_OK_HR);
    EXPECT_EQ(u, cell);
    // One count across interfaces: create 1 + three QIs.
    EXPECT_EQ(add_ref(MfIface::MediaBuffer, b1), 5u);
    for (u32 expect = 4; expect > 0; --expect) {
        EXPECT_EQ(release(MfIface::MediaBuffer, b1), expect);
    }
    EXPECT_EQ(release(MfIface::Sample, cell), 0u);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfObjectTableP, ReleaseToZeroCallsOnFinalReleaseOnceAndFreesEveryCell) {
    int finals = 0;
    auto obj = std::make_shared<TestObject>(0, &finals);
    const GuestAddr cell = mgr.table().create(marshaler, obj, MfIface::Sample);
    auto [h, buf] = qi(MfIface::Sample, cell, MfObjectTable::iid(MfIface::MediaBuffer));
    ASSERT_EQ(h, S_OK_HR);
    EXPECT_EQ(release(MfIface::Sample, cell), 1u);
    EXPECT_EQ(finals, 0);
    EXPECT_EQ(release(MfIface::MediaBuffer, buf), 0u);
    EXPECT_EQ(finals, 1);
    EXPECT_FALSE(mgr.table().find(cell).has_value());
    EXPECT_FALSE(mgr.table().find(buf).has_value());
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
    // A call on a freed cell is refused, never reaches the object again.
    EXPECT_EQ(call_export(MfObjectTable::slot_thunk_name(MfIface::Sample, 2), {cell}), E_POINTER_HR);
    EXPECT_EQ(finals, 1);
    // Freed cells are reused for the next object of the same size.
    auto next = std::make_shared<TestObject>();
    const GuestAddr again = mgr.table().create(marshaler, next, MfIface::Sample);
    EXPECT_TRUE(again == cell || again == buf);
    EXPECT_EQ(mgr.table().release_object(marshaler, next), 0u);
}

TEST_P(MfObjectTableP, VariableCellSizeHoldsVtableAtOffsetZero) {
    auto obj = std::make_shared<TestObject>(64);
    const GuestAddr cell = mgr.table().create(marshaler, obj, MfIface::Sample);
    ASSERT_NE(cell, 0u);
    auto thunk = thunks.get_thunk_address("mfplat.dll", MfObjectTable::slot_thunk_name(MfIface::Sample, 0));
    ASSERT_TRUE(thunk.is_ok());
    const GuestAddr vtable = static_cast<GuestAddr>(rd_ptr(cell));
    EXPECT_EQ(rd_ptr(vtable), thunk.value());
    // The rest of the 64 bytes is the object's, zeroed.
    for (GuestAddr off = ptr_size(); off < 64; off += 4) EXPECT_EQ(rd32(cell + off), 0u) << off;
    // The next cell does not overlap it.
    auto other = std::make_shared<TestObject>();
    const GuestAddr second = mgr.table().create(marshaler, other, MfIface::Sample);
    EXPECT_TRUE(second >= cell + 64 || second + 16 <= cell);
    EXPECT_EQ(mgr.table().release_object(marshaler, other), 0u);
    EXPECT_EQ(mgr.table().release_object(marshaler, obj), 0u);
}

TEST_P(MfObjectTableP, EveryInterfaceSlotHasARegisteredThunk) {
    for (usize i = 0; i < kMfIfaceCount; ++i) {
        const auto iface = static_cast<MfIface>(i);
        for (u32 s = 0; s < MfObjectTable::slot_count(iface); ++s) {
            const auto name = MfObjectTable::slot_thunk_name(iface, s);
            auto it = index.find(name);
            ASSERT_NE(it, index.end()) << name;
            EXPECT_EQ(exports.entries[it->second].stdcall_bytes,
                      MfObjectTable::slot_stdcall_bytes(iface, s)) << name;
        }
    }
}

// The Media Session, sink and EVR cells. Expected values are summed by hand
// from the SDK 10.0.26100 prototypes quoted in each comment.
TEST(MfObjectTableM6, SlotCountsFromTheHeaders) {
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::MediaSession), 17u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::TopologyNode), 49u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::VideoDisplayControl), 19u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::D3D9DeviceManager), 10u);
}

TEST(MfObjectTableM6, StdcallBytesFromTheHeaders) {
    // mfidl.h: Start(const GUID*, const PROPVARIANT*) -> this + 2 pointers.
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::MediaSession, 9), 12u);
    EXPECT_STREQ(MfObjectTable::slot_method_name(MfIface::MediaSession, 9), "Start");
    // GetFullTopology(DWORD, TOPOID, IMFTopology**) -> 4 + 4 + 8 + 4.
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::MediaSession, 16), 20u);
    // IMFPresentationClock::Start(LONGLONG) -> this + 8.
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::PresentationClock, 13), 12u);
    // IMFTopology::GetNodeByID(TOPOID, IMFTopologyNode**) -> 4 + 8 + 4.
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::Topology, 40), 16u);
    // IMFTopologyNode::SetTopoNodeID(TOPOID) -> 4 + 8.
    EXPECT_STREQ(MfObjectTable::slot_method_name(MfIface::TopologyNode, 37), "SetTopoNodeID");
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::TopologyNode, 37), 12u);
    // IMFTimer::SetTimer(DWORD, LONGLONG, IMFAsyncCallback*, IUnknown*, IUnknown**) -> 4+4+8+4+4+4.
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::Timer, 3), 28u);
    // IMFSimpleAudioVolume::SetMasterVolume(float) -> 4 + 4.
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::SimpleAudioVolume, 3), 8u);
    // IMFVideoPositionMapper::MapOutputCoordinateToInputStream(float, float, DWORD, DWORD, float*, float*).
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::VideoPositionMapper, 3), 28u);
    // IMFMediaSinkPreroll::NotifyPreroll(MFTIME) -> 4 + 8.
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::MediaSinkPreroll, 3), 12u);
    // IMFClockStateSink::OnClockStart(MFTIME, LONGLONG) -> 4 + 8 + 8.
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::ClockStateSink, 3), 20u);
    // IDirect3DDeviceManager9::ResetDevice(IDirect3DDevice9*, UINT) -> 4 + 4 + 4.
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::D3D9DeviceManager, 3), 12u);
    // Guest calls: OnProcessSample(REFGUID, DWORD, LONGLONG, LONGLONG, const BYTE*, DWORD).
    EXPECT_EQ(mfsession::kGuestSlotBytes.on_process_sample, 36u);
    EXPECT_EQ(mfsession::kSlot_IMFSampleGrabberSinkCallback_OnProcessSample.slot, 9u);
    // OnProcessSampleEx(..., IMFAttributes*) adds one pointer.
    EXPECT_EQ(mfsession::kGuestSlotBytes.on_process_sample_ex, 40u);
    EXPECT_EQ(mfsession::kSlot_IMFSampleGrabberSinkCallback2_OnProcessSampleEx.slot, 11u);
    EXPECT_EQ(mfsession::kGuestSlotBytes.on_clock_set_rate, 16u);  // this, MFTIME, float
    // IMediaEventSink::Notify(long, LONG_PTR, LONG_PTR) (strmif.h).
    EXPECT_EQ(mfsession::kGuestSlotBytes.notify, 16u);
}

TEST(MfObjectTableM6, IidsFromTheHeaders) {
    EXPECT_EQ(MfObjectTable::iid(MfIface::MediaSession),
              mf_guid(0x90377834, 0x21d0, 0x4dee, 0x82, 0x14, 0xba, 0x2e, 0x3e, 0x6c, 0x11, 0x27));
    EXPECT_EQ(mfsession::IID_IMFSampleGrabberSinkCallback2,
              mf_guid(0xca86aa50, 0xc46e, 0x429e, 0xab, 0x27, 0x16, 0xd6, 0xac, 0x68, 0x44, 0xcb));
    struct I { MfIface i; const MfGuid& g; };
    const I ids[] = {
        {MfIface::MediaSession, mfsession::IID_IMFMediaSession}, {MfIface::Topology, mfsession::IID_IMFTopology},
        {MfIface::TopologyNode, mfsession::IID_IMFTopologyNode}, {MfIface::TopoLoader, mfsession::IID_IMFTopoLoader},
        {MfIface::PresentationClock, mfsession::IID_IMFPresentationClock},
        {MfIface::PresentationTimeSource, mfsession::IID_IMFPresentationTimeSource},
        {MfIface::ClockStateSink, mfsession::IID_IMFClockStateSink}, {MfIface::Timer, mfsession::IID_IMFTimer},
        {MfIface::Shutdown, mfsession::IID_IMFShutdown}, {MfIface::MediaSink, mfsession::IID_IMFMediaSink},
        {MfIface::StreamSink, mfsession::IID_IMFStreamSink},
        {MfIface::MediaSinkPreroll, mfsession::IID_IMFMediaSinkPreroll},
        {MfIface::SimpleAudioVolume, mfsession::IID_IMFSimpleAudioVolume},
        {MfIface::AudioStreamVolume, mfsession::IID_IMFAudioStreamVolume},
        {MfIface::AudioPolicy, mfsession::IID_IMFAudioPolicy},
        {MfIface::VideoDisplayControl, mfsession::IID_IMFVideoDisplayControl},
        {MfIface::VideoRenderer, mfsession::IID_IMFVideoRenderer},
        {MfIface::VideoPresenter, mfsession::IID_IMFVideoPresenter},
        {MfIface::VideoDeviceID, mfsession::IID_IMFVideoDeviceID},
        {MfIface::TopologyServiceLookup, mfsession::IID_IMFTopologyServiceLookup},
        {MfIface::VideoMixerControl2, mfsession::IID_IMFVideoMixerControl2},
        {MfIface::VideoPositionMapper, mfsession::IID_IMFVideoPositionMapper},
        {MfIface::VideoMixerBitmap, mfsession::IID_IMFVideoMixerBitmap},
        {MfIface::VideoProcessor, mfsession::IID_IMFVideoProcessor},
        {MfIface::DesiredSample, mfsession::IID_IMFDesiredSample},
        {MfIface::TopologyNodeAttributeEditor, mfsession::IID_IMFTopologyNodeAttributeEditor},
        {MfIface::QualityManager, mfsession::IID_IMFQualityManager},
        {MfIface::WorkQueueServicesEx, mfsession::IID_IMFWorkQueueServicesEx},
        {MfIface::LocalMFTRegistration, mfsession::IID_IMFLocalMFTRegistration},
        {MfIface::SequencerSource, mfsession::IID_IMFSequencerSource},
        {MfIface::MediaSourceTopologyProvider, mfsession::IID_IMFMediaSourceTopologyProvider},
        {MfIface::EvrVideoStreamControl, mfsession::IID_IEVRVideoStreamControl},
        {MfIface::D3D9DeviceManager, mfsession::IID_IDirect3DDeviceManager9},
        {MfIface::NamedPropertyStore, mfsession::IID_INamedPropertyStore},
        // evr.dll's D3D9 allocator shares M4's cell: one IID.
        {MfIface::VideoSampleAllocator, mfsession::IID_IMFVideoSampleAllocator},
    };
    for (const I& x : ids) EXPECT_EQ(MfObjectTable::iid(x.i), x.g) << MfObjectTable::interface_name(x.i);
    // Constants the later tasks rely on (mfidl.h, mfapi.h, mferror.h).
    EXPECT_EQ(mfsession::kPRESENTATION_CURRENT_POSITION, 0x7fffffffffffffffull);
    EXPECT_EQ(mfsession::kMESessionStarted, 103u);
    EXPECT_EQ(mfsession::kMF_TOPOSTATUS_ENDED, 400u);
    EXPECT_EQ(mfsession::kMF_E_SESSION_PAUSEWHILESTOPPED, 0xc00d36fcu);
    EXPECT_EQ(mfsession::kMF_E_SHUTDOWN, 0xc00d3e85u);
    EXPECT_EQ(mfsession::kMFSESSIONCAP_DOES_NOT_USE_NETWORK, 0x40u);
}

INSTANTIATE_TEST_SUITE_P(, MfObjectTableP, ::testing::Bool(), bits_name);

} // namespace

// ---- MfAttributeStore: blobs and enumeration order (mf_platform_probe) --------

#include "mf_oracle_replay.hpp"

namespace {

using vitreo::winapi::mftest::Recording;
using vitreo::winapi::mftest::Row;

// Probe-private keys of mf_platform_probe.c.
constexpr MfGuid pk(u32 n) { return mf_guid(0x7a1d0000u + n, 0x1111, 0x4a4a, 0x9b, 0x9b, 1, 2, 3, 4, 5, static_cast<u8>(n)); }
constexpr MfGuid V_GUID = mf_guid(0x5e5e5e5e, 0x2222, 0x4b4b, 0x8c, 0x8c, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff);

class MfAttributeStoreTest : public MfPlatformFixture {
protected:
    Recording rec() const { return Recording::load("mf_platform_probe", is64 ? 64 : 32); }
    std::shared_ptr<MfAttributeObject> obj = std::make_shared<MfAttributeObject>(mgr.runtime());
    MfAttributeStore& st() { return obj->attrs; }
    /// mf_platform_probe.c set_one(): the probe's value of each type.
    void set_one(int which) {
        MfAttributeStore::Item it;
        switch (which) {
            case 0: it.key = pk(1); it.vt = kVtUi4; it.u32v = 0x11223344u; break;
            case 1: it.key = pk(2); it.vt = kVtUi8; it.u64v = 0x1122334455667788ull; break;
            case 2: it.key = pk(3); it.vt = kVtR8; it.dbl = 1.5; break;
            case 3: it.key = pk(4); it.vt = kVtClsid; it.guid = V_GUID; break;
            case 4: it.key = pk(5); it.vt = kVtLpwstr; it.str = u"abc"; break;
            case 5: it.key = pk(6); it.vt = kVtBlob; it.blob = {1, 2, 3, 4, 5}; break;
            case 6: it.key = pk(7); it.vt = kVtUnknown; it.punk = make_fake(); break;
        }
        st().set(marshaler, it);
    }
    std::string hex_lines(const Recording& r, const std::string& name) {
        std::string all;
        for (int line = 0;; ++line) {
            const std::string prefix = name + "[" + std::to_string(line) + "]: ";
            bool found = false;
            for (const auto& l : r.section("Attribute blobs")) {
                if (l.rfind(prefix, 0) == 0) { all += (all.empty() ? "" : " ") + l.substr(prefix.size()); found = true; }
            }
            if (!found) return all;
        }
    }
    std::string hex_of(const std::vector<u8>& b) {
        std::string s;
        char t[4];
        for (u8 v : b) { std::snprintf(t, sizeof t, "%02x", v); s += (s.empty() ? "" : " ") + std::string(t); }
        return s;
    }
};

TEST_P(MfAttributeStoreTest, BlobLayoutMatchesRecording) {
    const Recording r = rec();
    EXPECT_EQ(std::to_string(st().blob_size()), r.row("MFGetAttributesAsBlobSize empty").rest);
    const char* names[] = {"UINT32", "UINT64", "DOUBLE", "GUID", "STRING", "BLOB", "IUNKNOWN"};
    for (int i = 0; i < 7; ++i) {
        st().clear(marshaler);
        set_one(i);
        const u32 size = st().blob_size();
        EXPECT_EQ(std::to_string(size), r.row(std::string("MFGetAttributesAsBlobSize ") + names[i]).rest) << names[i];
        const GuestAddr buf = alloc(size + 8);
        EXPECT_EQ(st().to_blob(marshaler, buf, size), r.row(std::string("MFGetAttributesAsBlob ") + names[i]).hr);
        EXPECT_EQ(hex_of(read_bytes(buf, size)), hex_lines(r, std::string("blob ") + names[i])) << names[i];
        auto back = std::make_shared<MfAttributeObject>(mgr.runtime());
        EXPECT_EQ(back->attrs.from_blob(marshaler, buf, size), S_OK_HR);
        EXPECT_EQ("count=" + std::to_string(back->attrs.count()),
                  r.row(std::string("MFInitAttributesFromBlob ") + names[i]).rest) << names[i];
        if (i < 6) EXPECT_TRUE(MfAttributeStore::compare(st(), back->attrs, 2).value_or(false)) << names[i];
        if (size > 0)
            EXPECT_EQ(st().to_blob(marshaler, buf, size - 1), r.row(std::string("MFGetAttributesAsBlob ") + names[i] + " short by 1").hr);
    }
    st().clear(marshaler);
    for (int i = 0; i < 6; ++i) set_one(i);
    const u32 size = st().blob_size();
    EXPECT_EQ(std::to_string(size), r.row("MFGetAttributesAsBlobSize six types").rest);
    const GuestAddr buf = alloc(size + 8);
    fill(buf, size + 8, 0);
    ASSERT_EQ(st().to_blob(marshaler, buf, size), S_OK_HR);
    auto b = std::make_shared<MfAttributeObject>(mgr.runtime());
    b->attrs.set_u32(marshaler, mf_guid(0x100, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1), 9);  // replaced by the blob
    EXPECT_EQ(b->attrs.from_blob(marshaler, buf, size), r.row("MFInitAttributesFromBlob six types").hr);
    EXPECT_EQ("equal=" + std::string(MfAttributeStore::compare(st(), b->attrs, 2).value_or(false) ? "1" : "0") +
                  " count=" + std::to_string(b->attrs.count()),
              r.row("MFInitAttributesFromBlob six types").rest);
    auto c = std::make_shared<MfAttributeObject>(mgr.runtime());
    EXPECT_EQ(c->attrs.from_blob(marshaler, buf, size - 1), r.row("MFInitAttributesFromBlob truncated by 1").hr);
    EXPECT_EQ(c->attrs.from_blob(marshaler, buf, 0), r.row("MFInitAttributesFromBlob size 0").hr);
    EXPECT_EQ(c->attrs.from_blob(marshaler, buf, size + 8), r.row("MFInitAttributesFromBlob larger by 8").hr);
    // One UINT32 item with each dword overwritten by 0x7777.
    st().clear(marshaler);
    set_one(0);
    const u32 one = st().blob_size();
    const GuestAddr ob = alloc(one);
    ASSERT_EQ(st().to_blob(marshaler, ob, one), S_OK_HR);
    const std::vector<u8> orig = read_bytes(ob, one);
    for (u32 off = 4; off + 4 <= one; off += 4) {
        std::vector<u8> copy = orig;
        copy[off] = 0x77; copy[off + 1] = 0x77; copy[off + 2] = 0; copy[off + 3] = 0;
        const GuestAddr cb = put_bytes(copy);
        auto d = std::make_shared<MfAttributeObject>(mgr.runtime());
        EXPECT_EQ(d->attrs.from_blob(marshaler, cb, one),
                  r.row("MFInitAttributesFromBlob UINT32 dword " + std::to_string(off) + " = 0x7777").hr) << off;
    }
    st().clear(marshaler);
}

TEST_P(MfAttributeStoreTest, BlobMagicMatchesRecording) {
    // mf_m1_addenda_probe "Recorded-gap choices": the first dword is the
    // magic; a blob without it is refused and the store keeps its items.
    const Recording r = Recording::load("mf_m1_addenda_probe", is64 ? 64 : 32);
    const MfGuid avg_bitrate = mf_guid(0x20332624, 0xfb0d, 0x4d9e, 0xbd, 0x0d, 0xcb, 0xf6, 0x78, 0x6c, 0x10, 0x2e);
    const MfGuid interlace = mf_guid(0xe2724bb8, 0xe676, 0x4806, 0xb4, 0xb2, 0xa8, 0xd6, 0xef, 0xb4, 0x4c, 0xcd);
    auto a = std::make_shared<MfAttributeObject>(mgr.runtime());
    a->attrs.set_u32(marshaler, avg_bitrate, 7);
    const u32 size = a->attrs.blob_size();
    const GuestAddr buf = alloc(size);
    ASSERT_EQ(a->attrs.to_blob(marshaler, buf, size), S_OK_HR);
    const std::vector<u8> good = read_bytes(buf, size);
    auto b = std::make_shared<MfAttributeObject>(mgr.runtime());
    b->attrs.set_u32(marshaler, interlace, 3);
    for (int i = 0; i < 4; ++i) {
        std::vector<u8> c = good;
        c[i] ^= 0x20;
        const u32 h = b->attrs.from_blob(marshaler, put_bytes(c), size);
        char line[64];
        std::snprintf(line, sizeof line, "%08x count=%u", h, static_cast<u32>(b->attrs.count()));
        EXPECT_EQ(line, r.row("MFInitAttributesFromBlob magic byte " + std::to_string(i) + " flipped").line.substr(
                            std::string("MFInitAttributesFromBlob magic byte 0 flipped -> ").size()));
    }
    std::vector<u8> z = good;
    std::fill(z.begin(), z.begin() + 4, 0);
    EXPECT_EQ(b->attrs.from_blob(marshaler, put_bytes(z), size), r.row("MFInitAttributesFromBlob magic zero").hr);
    std::vector<u8> k = good;
    k[8] ^= 1;
    EXPECT_EQ(b->attrs.from_blob(marshaler, put_bytes(k), size), r.row("MFInitAttributesFromBlob key byte flipped").hr);
    a->attrs.clear(marshaler);
    b->attrs.clear(marshaler);
}

TEST_P(MfAttributeStoreTest, EnumerationOrderMatchesRecording) {
    const Recording r = rec();
    // mf_platform_probe.c K_ORD_A..F, inserted F A D B E C.
    const std::pair<char, MfGuid> keys[] = {
        {'A', mf_guid(0x100, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1)}, {'B', mf_guid(0x1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1)},
        {'C', mf_guid(0x200, 0x100, 1, 0, 0, 0, 0, 0, 0, 0, 1)}, {'D', mf_guid(0x200, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1)},
        {'E', mf_guid(0x300, 1, 1, 0, 0, 0, 0, 0, 0, 0, 2)}, {'F', mf_guid(0x300, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1)}};
    const auto key = [&](char c) { for (const auto& [n, g] : keys) if (n == c) return g; return MfGuid{}; };
    const auto order = [&] {
        std::string s;
        for (const auto& it : st().items()) for (const auto& [n, g] : keys) if (g == it.key) s += n;
        return s;
    };
    u32 v = 0;
    for (char c : std::string("FADBEC")) st().set_u32(marshaler, key(c), v++);
    EXPECT_EQ(order(), r.fact("attribute order inserted FADBEC: "));
    st().set_u64(marshaler, key('A'), 5);
    EXPECT_EQ(order(), r.fact("attribute order after replace A: "));
    st().erase(marshaler, key('D'));
    EXPECT_EQ(order(), r.fact("attribute order after delete D: "));
}

INSTANTIATE_TEST_SUITE_P(, MfAttributeStoreTest, ::testing::Bool(), bits_name);

} // namespace
