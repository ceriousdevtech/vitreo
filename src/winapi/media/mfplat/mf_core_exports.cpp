// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_core_exports.hpp"

#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_export_args.hpp"
#include "winapi/media/mfplat/mf_byte_stream.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_image_layout.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"

#include <string>
#include <vector>

namespace vitreo::winapi::inline mfplat {

namespace {

using mfx::Args;
using mfx::Builder;
using mfx::store_out;

constexpr u32 S_OK_HR = 0;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;

bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

} // namespace

u32 mf_get_plane_size_export(Marshaler& m, const mfx::Args& a) {
    u32 v = 0;
    const u32 hr = mf_get_plane_size(a.d(0), a.d(1), a.d(2), &v);
    return store_out(m, a.p(3), v) ? hr : E_POINTER_HR;
}

DllExports create_mfplat_core_exports(MfPlatManager& mgr) {
    DllExports exports;
    Builder b{exports};
    MfWorkQueues& wq = mgr.queues();
    MfAsync& as = mgr.async();
    MfBuffers& buf = mgr.buffers();
    MfMediaTypeHelpers& ty = mgr.types();
    MfByteStreams& bs = mgr.byte_streams();

    // ---- work queues (mfapi.h) -------------------------------------------------
    b.hr("MFAllocateWorkQueue", "p", [&wq](Marshaler& m, const Args& a) {
        return wq.allocate(m, MfWorkQueues::kTypeStandard, a.p(0));
    });
    b.hr("MFAllocateWorkQueueEx", "dp", [&wq](Marshaler& m, const Args& a) { return wq.allocate(m, a.d(0), a.p(1)); });
    b.hr("MFAllocateSerialWorkQueue", "dp",
         [&wq](Marshaler& m, const Args& a) { return wq.allocate_serial(m, a.d(0), a.p(1)); });
    b.hr("MFLockWorkQueue", "d", [&wq](Marshaler&, const Args& a) { return wq.lock(a.d(0)); });
    b.hr("MFUnlockWorkQueue", "d", [&wq](Marshaler&, const Args& a) { return wq.unlock(a.d(0)); });
    b.hr("MFLockSharedWorkQueue", "pdpp",
         [&wq](Marshaler& m, const Args& a) { return wq.lock_shared(m, a.p(0), a.i(1), a.p(2), a.p(3)); });
    b.hr("MFPutWorkItem", "dpp", [&wq](Marshaler& m, const Args& a) { return wq.put(m, a.d(0), 0, a.p(1), a.p(2)); });
    b.hr("MFPutWorkItem2", "ddpp",
         [&wq](Marshaler& m, const Args& a) { return wq.put(m, a.d(0), a.i(1), a.p(2), a.p(3)); });
    b.hr("MFPutWorkItemEx", "dp", [&wq](Marshaler& m, const Args& a) { return wq.put_result(m, a.d(0), 0, a.p(1)); });
    b.hr("MFPutWorkItemEx2", "ddp",
         [&wq](Marshaler& m, const Args& a) { return wq.put_result(m, a.d(0), a.i(1), a.p(2)); });
    b.hr("MFPutWaitingWorkItem", "pdpp", [&wq](Marshaler& m, const Args& a) {
        return wq.put_waiting(m, a.p(0), a.i(1), a.p(2), a.p(3));  // HANDLE is pointer-sized
    });
    b.hr("MFScheduleWorkItem", "ppqp", [&wq](Marshaler& m, const Args& a) {
        return wq.schedule_callback(m, a.p(0), a.p(1), static_cast<i64>(a.q(2)), a.p(3));
    });
    b.hr("MFScheduleWorkItemEx", "pqp",
         [&wq](Marshaler& m, const Args& a) { return wq.schedule(m, a.p(0), static_cast<i64>(a.q(1)), a.p(2)); });
    b.hr("MFCancelWorkItem", "q", [&wq](Marshaler& m, const Args& a) { return wq.cancel(m, a.q(0)); });
    b.hr("MFAddPeriodicCallback", "ppp",
         [&wq](Marshaler& m, const Args& a) { return wq.add_periodic(m, a.p(0), a.p(1), a.p(2)); });
    b.hr("MFRemovePeriodicCallback", "d", [&wq](Marshaler& m, const Args& a) { return wq.remove_periodic(m, a.d(0)); });
    b.hr("MFGetTimerPeriodicity", "p", [](Marshaler& m, const Args& a) {
        return store_out(m, a.p(0), MfWorkQueues::timer_periodicity_ms()) ? S_OK_HR : E_POINTER_HR;
    });
    b.hr("MFBeginRegisterWorkQueueWithMMCSS", "dpdpp", [&wq](Marshaler& m, const Args& a) {
        return wq.begin_register_mmcss(m, a.d(0), a.p(1), a.d(2), 0, a.p(3), a.p(4));
    });
    b.hr("MFBeginRegisterWorkQueueWithMMCSSEx", "dpddpp", [&wq](Marshaler& m, const Args& a) {
        return wq.begin_register_mmcss(m, a.d(0), a.p(1), a.d(2), a.i(3), a.p(4), a.p(5));
    });
    b.hr("MFEndRegisterWorkQueueWithMMCSS", "pp",
         [&wq](Marshaler& m, const Args& a) { return wq.end_register_mmcss(m, a.p(0), a.p(1)); });
    b.hr("MFBeginUnregisterWorkQueueWithMMCSS", "dpp",
         [&wq](Marshaler& m, const Args& a) { return wq.begin_unregister_mmcss(m, a.d(0), a.p(1), a.p(2)); });
    b.hr("MFEndUnregisterWorkQueueWithMMCSS", "p",
         [&wq](Marshaler& m, const Args& a) { return wq.end_unregister_mmcss(m, a.p(0)); });
    b.hr("MFGetWorkQueueMMCSSClass", "dpp",
         [&wq](Marshaler& m, const Args& a) { return wq.mmcss_class(m, a.d(0), a.p(1), a.p(2)); });
    b.hr("MFGetWorkQueueMMCSSTaskId", "dp",
         [&wq](Marshaler& m, const Args& a) { return wq.mmcss_task_id(m, a.d(0), a.p(1)); });
    b.hr("MFGetWorkQueueMMCSSPriority", "dp",
         [&wq](Marshaler& m, const Args& a) { return wq.mmcss_priority(m, a.d(0), a.p(1)); });
    b.hr("MFRegisterPlatformWithMMCSS", "ppd",
         [&wq](Marshaler& m, const Args& a) { return wq.register_platform_mmcss(m, a.p(0), a.p(1), a.i(2)); });
    b.hr("MFUnregisterPlatformFromMMCSS", "", [&wq](Marshaler&, const Args&) { return wq.unregister_platform_mmcss(); });

    // ---- async results, events, collections, samples -----------------------------
    b.hr("MFCreateAsyncResult", "pppp",
         [&as](Marshaler& m, const Args& a) { return as.create_result(m, a.p(0), a.p(1), a.p(2), a.p(3)); });
    b.hr("MFInvokeCallback", "p",
         [&wq](Marshaler& m, const Args& a) { return wq.put_result(m, MfWorkQueues::kStandard, 0, a.p(0)); });
    b.hr("MFCreateMediaEvent", "dpdpp", [&mgr](Marshaler& m, const Args& a) {
        return mgr.events().create_event(m, a.d(0), a.p(1), a.d(2), a.p(3), a.p(4));
    });
    b.hr("MFCreateEventQueue", "p", [&mgr](Marshaler& m, const Args& a) { return mgr.events().create_queue(m, a.p(0)); });
    b.hr("MFCreateCollection", "p",
         [&mgr](Marshaler& m, const Args& a) { return mgr.collections().create(m, a.p(0)); });
    b.hr("MFCreateSample", "p", [&mgr](Marshaler& m, const Args& a) { return mgr.samples().create(m, a.p(0)); });
    b.hr("MFCreateTrackedSample", "p",
         [&mgr](Marshaler& m, const Args& a) { return mgr.samples().create_tracked(m, a.p(0)); });

    // ---- buffers and image helpers ------------------------------------------------
    b.hr("MFCreateMemoryBuffer", "dp", [&buf](Marshaler& m, const Args& a) { return buf.create_memory(m, a.d(0), a.p(1)); });
    b.hr("MFCreateAlignedMemoryBuffer", "ddp",
         [&buf](Marshaler& m, const Args& a) { return buf.create_aligned(m, a.d(0), a.d(1), a.p(2)); });
    b.hr("MFCreate2DMediaBuffer", "ddddp", [&buf](Marshaler& m, const Args& a) {
        return buf.create_2d(m, a.d(0), a.d(1), a.d(2), a.d(3) != 0, a.p(4));
    });
    b.hr("MFCreateMediaBufferFromMediaType", "pqddp", [&buf](Marshaler& m, const Args& a) {
        return buf.create_from_media_type(m, a.p(0), static_cast<i64>(a.q(1)), a.d(2), a.d(3), a.p(4));
    });
    b.hr("MFCreateMediaBufferWrapper", "pddp",
         [&buf](Marshaler& m, const Args& a) { return buf.create_wrapper(m, a.p(0), a.d(1), a.d(2), a.p(3)); });
    b.hr("MFCreateLegacyMediaBufferOnMFMediaBuffer", "ppdp",
         [&buf](Marshaler& m, const Args& a) { return buf.create_legacy(m, a.p(0), a.p(1), a.d(2), a.p(3)); });
    b.hr("MFCopyImage", "pdpddd", [&buf](Marshaler& m, const Args& a) {
        return buf.copy_image(m, a.p(0), a.i(1), a.p(2), a.i(3), a.d(4), a.d(5));
    });
    b.add("MFHeapAlloc", "pdpdd", [&buf](Marshaler& m, const Args& a) {
        // void* MFHeapAlloc(size_t, ULONG, char*, int, EAllocationType): the
        // size is pointer-sized.
        m.set_return(buf.heap_alloc(m, a.p(0), a.d(1)));
    });
    b.add("MFHeapFree", "p", [&buf](Marshaler&, const Args& a) { buf.heap_free(a.p(0)); });
    b.hr("MFCalculateImageSize", "pddp", [](Marshaler& m, const Args& a) {
        MfGuid sub{};
        if (!MfAttributeStore::read_guid(m, a.p(0), sub)) {
            (void)m.raise_access_violation(false, a.p(0));
            return E_POINTER_HR;
        }
        u32 v = 0;
        const u32 hr = mf_calculate_image_size(mfguid::is_base(sub), sub.data1, a.d(1), a.d(2), &v);
        return store_out(m, a.p(3), v) ? hr : E_POINTER_HR;
    });
    b.hr("MFCalculateBitmapImageSize", "pdpp", [](Marshaler& m, const Args& a) {
        // MFCalculateBitmapImageSize(const BITMAPINFOHEADER*, UINT32 cbBufSize,
        // UINT32* pcbImageSize, BOOL* pbKnown): recorded cbBufSize 39 and 0
        // refused with both outputs untouched; pbKnown is _Out_opt_ (mfapi.h).
        const GuestAddr bmi = a.p(0);
        if (a.d(1) < 40) return E_INVALIDARG_HR;
        auto w = m.read_u32(bmi + 4), h = m.read_u32(bmi + 8);
        auto bits = m.read_u16(bmi + 14);
        auto comp = m.read_u32(bmi + 16), img = m.read_u32(bmi + 20);
        if (w.is_err() || h.is_err() || bits.is_err() || comp.is_err() || img.is_err()) {
            (void)m.raise_access_violation(false, bmi);
            return E_POINTER_HR;
        }
        u32 size = 0;
        bool known = false;
        const u32 hr = mf_calculate_bitmap_image_size(static_cast<i32>(w.value()), static_cast<i32>(h.value()), bits.value(),
                                                      comp.value(), img.value(), &size, &known);
        if (hr != S_OK_HR && hr != 0x80070216u) return hr;
        if (!store_out(m, a.p(2), size)) return E_POINTER_HR;
        if (a.p(3) != 0 && !store_out(m, a.p(3), known ? 1u : 0u)) return E_POINTER_HR;
        return hr;
    });
    b.hr("MFGetPlaneSize", "dddp", mf_get_plane_size_export);
    b.hr("MFGetStrideForBitmapInfoHeader", "ddp", [](Marshaler& m, const Args& a) {
        i32 v = 0;
        const u32 hr = mf_get_stride_for_bitmap_info_header(a.d(0), a.d(1), &v);
        return store_out(m, a.p(2), static_cast<u32>(v)) ? hr : E_POINTER_HR;
    });

    // ---- attribute blobs ---------------------------------------------------------
    b.hr("MFGetAttributesAsBlobSize", "pp", [&mgr](Marshaler& m, const Args& a) {
        u32 hr = S_OK_HR;
        auto items = MfAttributeStore::read_any(mgr.runtime(), m, a.p(0), hr);
        if (!items) return hr;
        MfAttributeStore st(mgr.runtime());
        st.assign_in_order(m, *items);  // the items as the store lists them
        const u32 size = st.blob_size();
        st.clear(m);
        return store_out(m, a.p(1), size) ? S_OK_HR : E_POINTER_HR;
    });
    b.hr("MFGetAttributesAsBlob", "ppd", [&mgr](Marshaler& m, const Args& a) {
        u32 hr = S_OK_HR;
        auto items = MfAttributeStore::read_any(mgr.runtime(), m, a.p(0), hr);
        if (!items) return hr;
        MfAttributeStore st(mgr.runtime());
        st.assign_in_order(m, *items);  // the items as the store lists them
        hr = st.to_blob(m, a.p(1), a.d(2));
        st.clear(m);
        // Recorded "MFGetAttributesAsBlob(NULL buf): exception c0000005".
        if (hr == E_POINTER_HR) (void)m.raise_access_violation(true, a.p(1));
        return hr;
    });
    b.hr("MFInitAttributesFromBlob", "ppd", [&mgr](Marshaler& m, const Args& a) {
        if (auto own = mgr.table().find_as<MfAttributeObject>(a.p(0))) return own->attrs.from_blob(m, a.p(1), a.d(2));
        MfAttributeStore st(mgr.runtime());
        u32 hr = st.from_blob(m, a.p(1), a.d(2));
        if (!failed(hr)) hr = st.copy_to(m, a.p(0));
        st.clear(m);
        return hr;
    });

    // ---- media-type helpers --------------------------------------------------------
    b.hr("MFInitMediaTypeFromWaveFormatEx", "ppd",
         [&ty](Marshaler& m, const Args& a) { return ty.init_from_wave_format_ex(m, a.p(0), a.p(1), a.d(2)); });
    b.hr("MFCreateWaveFormatExFromMFMediaType", "pppd",
         [&ty](Marshaler& m, const Args& a) { return ty.create_wave_format_ex(m, a.p(0), a.p(1), a.p(2), a.d(3)); });
    b.hr("MFInitMediaTypeFromVideoInfoHeader", "ppdp", [&ty](Marshaler& m, const Args& a) {
        return ty.init_from_video_info_header(m, a.p(0), a.p(1), a.d(2), a.p(3), false);
    });
    b.hr("MFInitMediaTypeFromVideoInfoHeader2", "ppdp", [&ty](Marshaler& m, const Args& a) {
        return ty.init_from_video_info_header(m, a.p(0), a.p(1), a.d(2), a.p(3), true);
    });
    b.hr("MFInitMediaTypeFromMPEG1VideoInfo", "ppdp", [&ty](Marshaler& m, const Args& a) {
        return ty.init_from_mpeg_video_info(m, a.p(0), a.p(1), a.d(2), a.p(3), false);
    });
    b.hr("MFInitMediaTypeFromMPEG2VideoInfo", "ppdp", [&ty](Marshaler& m, const Args& a) {
        return ty.init_from_mpeg_video_info(m, a.p(0), a.p(1), a.d(2), a.p(3), true);
    });
    b.hr("MFInitMediaTypeFromMFVideoFormat", "ppd",
         [&ty](Marshaler& m, const Args& a) { return ty.init_from_mf_video_format(m, a.p(0), a.p(1), a.d(2)); });
    b.hr("MFCreateMFVideoFormatFromMFMediaType", "ppp",
         [&ty](Marshaler& m, const Args& a) { return ty.create_mf_video_format(m, a.p(0), a.p(1), a.p(2)); });
    b.hr("MFInitVideoFormat", "pd", [&ty](Marshaler& m, const Args& a) { return ty.init_video_format(m, a.p(0), a.d(1)); });
    b.hr("MFInitVideoFormat_RGB", "pddd", [&ty](Marshaler& m, const Args& a) {
        return ty.init_video_format_rgb(m, a.p(0), a.d(1), a.d(2), a.d(3));
    });
    b.hr("MFCreateVideoMediaTypeFromSubtype", "pp",
         [&ty](Marshaler& m, const Args& a) { return ty.create_video_media_type_from_subtype(m, a.p(0), a.p(1)); });
    b.hr("MFCreateVideoMediaType", "pp",
         [&ty](Marshaler& m, const Args& a) { return ty.create_video_media_type(m, a.p(0), a.p(1)); });
    b.hr("MFCreateAudioMediaType", "pp",
         [&ty](Marshaler& m, const Args& a) { return ty.create_audio_media_type(m, a.p(0), a.p(1)); });
    b.hr("MFCreateAMMediaTypeFromMFMediaType", "pgp",
         [&ty](Marshaler& m, const Args& a) { return ty.create_am_media_type(m, a.p(0), a.g(1), a.p(2)); });
    b.hr("MFInitAMMediaTypeFromMFMediaType", "pgp",
         [&ty](Marshaler& m, const Args& a) { return ty.init_am_media_type(m, a.p(0), a.g(1), a.p(2)); });
    b.hr("MFInitMediaTypeFromAMMediaType", "pp",
         [&ty](Marshaler& m, const Args& a) { return ty.init_from_am_media_type(m, a.p(0), a.p(1)); });
    b.hr("MFCompareFullToPartialMediaType", "pp",
         [&ty](Marshaler& m, const Args& a) { return ty.compare_full_to_partial(m, a.p(0), a.p(1)); });
    b.hr("MFAverageTimePerFrameToFrameRate", "qpp",
         [&ty](Marshaler& m, const Args& a) { return ty.average_time_to_frame_rate(m, a.q(0), a.p(1), a.p(2)); });
    b.hr("MFGetUncompressedVideoFormat", "p",
         [&ty](Marshaler& m, const Args& a) { return ty.get_uncompressed_video_format(m, a.p(0)); });

    // ---- descriptors -----------------------------------------------------------------
    b.hr("MFCreateStreamDescriptor", "ddpp", [&mgr](Marshaler& m, const Args& a) {
        return mgr.descriptors().create_stream_descriptor(m, a.d(0), a.d(1), a.p(2), a.p(3));
    });
    b.hr("MFCreatePresentationDescriptor", "dpp", [&mgr](Marshaler& m, const Args& a) {
        return mgr.descriptors().create_presentation_descriptor(m, a.d(0), a.p(1), a.p(2));
    });
    b.hr("MFSerializePresentationDescriptor", "ppp",
         [&mgr](Marshaler& m, const Args& a) { return mgr.descriptors().serialize(m, a.p(0), a.p(1), a.p(2)); });
    b.hr("MFDeserializePresentationDescriptor", "dpp",
         [&mgr](Marshaler& m, const Args& a) { return mgr.descriptors().deserialize(m, a.d(0), a.p(1), a.p(2)); });

    // ---- byte streams ------------------------------------------------------------------
    b.hr("MFCreateFile", "dddpp",
         [&bs](Marshaler& m, const Args& a) { return bs.create_file(m, a.d(0), a.d(1), a.d(2), a.p(3), a.p(4)); });
    b.hr("MFBeginCreateFile", "dddpppp", [&bs](Marshaler& m, const Args& a) {
        return bs.begin_create_file(m, a.d(0), a.d(1), a.d(2), a.p(3), a.p(4), a.p(5), a.p(6));
    });
    b.hr("MFEndCreateFile", "pp", [&bs](Marshaler& m, const Args& a) { return bs.end_create_file(m, a.p(0), a.p(1)); });
    b.hr("MFCancelCreateFile", "p", [&bs](Marshaler& m, const Args& a) { return bs.cancel_create_file(m, a.p(0)); });
    b.hr("MFCreateTempFile", "dddp",
         [&bs](Marshaler& m, const Args& a) { return bs.create_temp_file(m, a.d(0), a.d(1), a.d(2), a.p(3)); });
    b.hr("MFCreateMFByteStreamOnStream", "pp",
         [&bs](Marshaler& m, const Args& a) { return bs.create_on_stream(m, a.p(0), a.p(1), false); });
    b.hr("MFCreateMFByteStreamOnStreamEx", "pp",
         [&bs](Marshaler& m, const Args& a) { return bs.create_on_stream(m, a.p(0), a.p(1), true); });
    b.hr("MFCreateStreamOnMFByteStream", "pp",
         [&bs](Marshaler& m, const Args& a) { return bs.create_stream_on(m, a.p(0), 0, a.p(1)); });
    b.hr("MFCreateStreamOnMFByteStreamEx", "ppp",
         [&bs](Marshaler& m, const Args& a) { return bs.create_stream_on(m, a.p(0), a.p(1), a.p(2)); });
    b.hr("MFCreateMFByteStreamWrapper", "pp",
         [&bs](Marshaler& m, const Args& a) { return bs.create_wrapper(m, a.p(0), a.p(1)); });
    return exports;
}

} // namespace vitreo::winapi::mfplat
