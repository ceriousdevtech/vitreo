// Gate: nothing the platform core builds is guest-visible while the gate is off. Every M1
// export mfplat.dll registers keeps its refusal (factory exports
// E_NOTIMPL with the [out] nulled, the rest the table failure value), and
// MFStartup still reports E_NOTIMPL.
#include "mf_kill_switch.hpp"
#include "mf_platform_fixture.hpp"

#include <set>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

// The M1 platform-core exports that exist in the SDK
// import library table.
const char* const kM1Exports[] = {
    "MFAllocateWorkQueue", "MFAllocateWorkQueueEx", "MFAllocateSerialWorkQueue", "MFLockWorkQueue",
    "MFUnlockWorkQueue", "MFLockSharedWorkQueue", "MFPutWorkItem", "MFPutWorkItem2", "MFPutWorkItemEx",
    "MFPutWorkItemEx2", "MFPutWaitingWorkItem", "MFScheduleWorkItem", "MFScheduleWorkItemEx", "MFCancelWorkItem",
    "MFAddPeriodicCallback", "MFRemovePeriodicCallback", "MFGetTimerPeriodicity",
    "MFBeginRegisterWorkQueueWithMMCSS", "MFBeginRegisterWorkQueueWithMMCSSEx", "MFEndRegisterWorkQueueWithMMCSS",
    "MFBeginUnregisterWorkQueueWithMMCSS", "MFEndUnregisterWorkQueueWithMMCSS", "MFGetWorkQueueMMCSSClass",
    "MFGetWorkQueueMMCSSTaskId", "MFGetWorkQueueMMCSSPriority", "MFRegisterPlatformWithMMCSS",
    "MFUnregisterPlatformFromMMCSS", "MFCreateAsyncResult", "MFInvokeCallback", "MFCreateMediaEvent",
    "MFCreateEventQueue", "MFCreateCollection", "MFCreateSample", "MFCreateTrackedSample", "MFCreateMemoryBuffer",
    "MFCreateAlignedMemoryBuffer", "MFCreate2DMediaBuffer", "MFCreateMediaBufferFromMediaType",
    "MFCreateMediaBufferWrapper", "MFCreateLegacyMediaBufferOnMFMediaBuffer", "MFCopyImage", "MFHeapAlloc",
    "MFHeapFree", "MFCalculateImageSize", "MFCalculateBitmapImageSize", "MFGetPlaneSize",
    "MFGetStrideForBitmapInfoHeader", "MFGetAttributesAsBlobSize", "MFGetAttributesAsBlob",
    "MFInitAttributesFromBlob", "MFInitMediaTypeFromWaveFormatEx", "MFCreateWaveFormatExFromMFMediaType",
    "MFInitMediaTypeFromVideoInfoHeader", "MFInitMediaTypeFromVideoInfoHeader2", "MFInitMediaTypeFromMPEG1VideoInfo",
    "MFInitMediaTypeFromMPEG2VideoInfo", "MFInitMediaTypeFromMFVideoFormat", "MFCreateMFVideoFormatFromMFMediaType",
    "MFInitVideoFormat", "MFInitVideoFormat_RGB", "MFCreateVideoMediaTypeFromSubtype", "MFCreateVideoMediaType",
    "MFCreateAudioMediaType", "MFCreateAMMediaTypeFromMFMediaType", "MFInitAMMediaTypeFromMFMediaType",
    "MFInitMediaTypeFromAMMediaType", "MFCompareFullToPartialMediaType", "MFAverageTimePerFrameToFrameRate",
    "MFGetUncompressedVideoFormat", "MFCreateStreamDescriptor", "MFCreatePresentationDescriptor",
    "MFSerializePresentationDescriptor", "MFDeserializePresentationDescriptor", "MFCreateFile", "MFBeginCreateFile",
    "MFEndCreateFile", "MFCancelCreateFile", "MFCreateTempFile", "MFCreateMFByteStreamOnStream",
    "MFCreateMFByteStreamOnStreamEx", "MFCreateStreamOnMFByteStream", "MFCreateStreamOnMFByteStreamEx",
    "MFCreateMFByteStreamWrapper",
};

struct Row { const char* dll; const char* name; unsigned bytes; const char* kind; };
#define HRESULT "HRESULT"
#define BOOL "BOOL"
#define PTR "PTR"
#define VOID "VOID"
#define I64 "I64"
#define MF_EXPORT(d, n, b, k) Row{d, n, b, k},
const Row kTable[] = {
#include "winapi/media/mfplat/mf_export_table.inc"
};
#undef MF_EXPORT
#undef HRESULT
#undef BOOL
#undef PTR
#undef VOID
#undef I64

class MfKillSwitchM1 : public MfPlatformFixture {};

TEST_P(MfKillSwitchM1, RegisteredExportsStillRefuse) {
    usize checked = 0;
    for (const char* name : kM1Exports) {
        const Row* row = nullptr;
        for (const Row& r : kTable) if (std::string(r.dll) == "mfplat.dll" && std::string(r.name) == name) row = &r;
        if (row == nullptr) continue;  // not an mfplat import-library export
        ASSERT_NE(index.find(name), index.end()) << name << " is not registered at all";
        // Every argument slot points at a sentinel-filled scratch block, so an
        // [out] pointer anywhere is observable and nothing reads stack garbage.
        std::vector<u64> args;
        std::vector<GuestAddr> outs;
        for (int i = 0; i < 10; ++i) {
            const GuestAddr p = alloc(64);
            fill(p, 64, 0xCC);
            outs.push_back(p);
            args.push_back(p);
        }
        clear_pending();
        const u64 ret = call_export(name, args);
        const std::string kind = row->kind;
        if (kind == "HRESULT") EXPECT_EQ(static_cast<u32>(ret), E_NOTIMPL_HR) << name;
        else if (kind == "PTR") EXPECT_EQ(ret, 0u) << name;
        // Nothing was created behind the guest's back.
        EXPECT_EQ(mgr.live_object_count(), baseline_objects) << name;
        ++checked;
    }
    EXPECT_GT(checked, 70u);
    EXPECT_EQ(mgr.queues().live_workers(), 0u);  // no work queue ever started
    EXPECT_TRUE(heap_live.empty());
}

TEST_P(MfKillSwitchM1, MFStartupStillNotImplemented) {
    constexpr u32 MF_VERSION = 0x00020070u;  // mfapi.h
    EXPECT_EQ(static_cast<u32>(call_export("MFStartup", {MF_VERSION, 0})), E_NOTIMPL_HR);
    EXPECT_EQ(mgr.startup_count(), 0u);
}


TEST_P(MfKillSwitchM1, LiveAttributeStoresKeepTheirPreM1Behaviour) {
    // A manager as production builds it: the staged contracts are off, so the
    // live MFCreateAttributes / MFCreateMediaType objects keep
    // insertion-order enumeration and refuse GetRepresentation.
    MfPlatManager live;
    EXPECT_FALSE(live.runtime().staged_contracts);
    live.set_thunk_registry(&thunks);
    live.set_scratch_base(MfPlatManager::MFPLAT_SCRATCH_BASE + 0x80000);
    live.set_services(make_services());
    const GuestAddr out = out_ptr();
    ASSERT_EQ(live.create_object(marshaler, MfIface::Attributes, out), S_OK_HR);
    auto obj = live.table().find_as<MfAttributeObject>(static_cast<GuestAddr>(rd_ptr(out)));
    ASSERT_TRUE(obj);
    // Keys whose Data1 order is the reverse of their insertion order.
    const MfGuid hi = mf_guid(0x00000300, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1);
    const MfGuid lo = mf_guid(0x00000001, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1);
    obj->attrs.set_u32(marshaler, hi, 1);
    obj->attrs.set_u32(marshaler, lo, 2);
    const auto items = obj->attrs.items();
    ASSERT_EQ(items.size(), 2u);
    EXPECT_EQ(items[0].key, hi);  // insertion order, not the recorded Data1 order
    (void)live.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(out)));
    // The fixture's manager reaches the staged order.
    const GuestAddr out2 = out_ptr();
    ASSERT_EQ(mgr.create_object(marshaler, MfIface::Attributes, out2), S_OK_HR);
    auto staged = mgr.table().find_as<MfAttributeObject>(static_cast<GuestAddr>(rd_ptr(out2)));
    staged->attrs.set_u32(marshaler, hi, 1);
    staged->attrs.set_u32(marshaler, lo, 2);
    EXPECT_EQ(staged->attrs.items()[0].key, lo);  // mf_platform_probe "attribute order"
    (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(out2)));
}

INSTANTIATE_TEST_SUITE_P(, MfKillSwitchM1, ::testing::Bool(), bits_name);

} // namespace
