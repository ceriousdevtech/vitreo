// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_video_profile.hpp"

#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mft/mft_constants.hpp"

namespace vitreo::winapi::inline mft {

using namespace mft;

const MftVideoProfile& h264_profile() {
    static const MftVideoProfile p = [] {
        MftVideoProfile v{};
        v.name = "H264Decoder";
        v.codec = vitreo::media::VideoCodec::H264;
        // "H264 QI IID_*": ICodecAPI, IMFQualityAdvise(2), IMFRealTimeClient(Ex), IMFGetService;
        // mf_m6_session_probe "CLSID_CMSH264DecoderMFT QI IMFRateSupport -> 00000000";
        // mf_m6_mft_service_probe "H264 QI IMFRateControl -> 00000000".
        v.companions = {MfIface::CodecApi, MfIface::QualityAdvise, MfIface::QualityAdvise2, MfIface::RealTimeClient,
                        MfIface::RealTimeClientEx, MfIface::GetService, MfIface::RateSupport, MfIface::RateControl};
        v.inputs = {MFVideoFormat_H264, MFVideoFormat_H264_ES};
        v.outputs = {MFVideoFormat_NV12, MFVideoFormat_YV12, MFVideoFormat_IYUV, MFVideoFormat_I420, MFVideoFormat_YUY2};
        v.outputs_after_change_8 = v.outputs;  // "H264 h264_a change 1 available output types ... count=5"
        v.outputs_after_change_10 = v.outputs;
        // "H264 attrs ..." in the recorded order, SDK-named GUIDs only.
        v.attributes = {
            {MF_SA_D3D11_AWARE, 1},
            {CODECAPI_AVDecVideoThumbnailGenerationMode, 0},
            {CODECAPI_AVDecVideoMaxCodedWidth, 8192},
            {CODECAPI_AVDecVideoMaxCodedHeight, 4320},
            {CODECAPI_AVDecNumWorkerThreads, 0xFFFFFFFFu},
            {MF_LOW_LATENCY, 0},
            {MFT_DECODER_QUALITY_MANAGEMENT_CUSTOM_CONTROL, 0},
            {MFT_DECODER_QUALITY_MANAGEMENT_RECOVERY_WITHOUT_ARTIFACTS, 1},
            {MF_SA_D3D_AWARE, 1},
            {MFT_DECODER_EXPOSE_OUTPUT_TYPES_IN_NATIVE_ORDER, 0},
            {CODECAPI_AVDecVideoAcceleration_H264, 1},
        };
        v.even_frame_size = true;
        v.size_limited = true;
        v.input_needs_frame_size = false;
        v.nv12_sized_types = false;
        v.h264_type_items = true;
        v.normalise_current_types = true;
        v.invalid_output_hr = kMfEInvalidMediaType;  // "H264 SetOutputType RGB32 (not listed) -> c00d36b4"
        v.input_needs_output_type = false;
        v.output_status_always_ready = false;
        v.input_info_flags = kMftInputStreamWholeSamples | kMftInputStreamSingleSamplePerBuffer |
                             kMftInputStreamFixedSampleSize;
        v.input_info_fixed_size = 4096;
        v.output_info_yuy2_size = true;
        v.set_output_bounds_supported = true;        // "H264 unconfigured SetOutputBounds -> 00000000"
        v.null_input_sample_hr = kEInvalidArg;       // "H264 args ProcessInput NULL sample -> 80070057"
        v.input_no_buffers_hr = kSOk;                // "H264 args ProcessInput sample with no buffers -> 00000000"
        v.null_status_hr = kSOk;                     // "H264 args ProcessOutput NULL pdwStatus -> c00d6d72"
        v.null_sample_checked_first = false;         // "H264 unconfigured ProcessOutput (NULL sample) -> c00d6d60"
        v.accept_input_while_draining = true;
        v.max_held_pictures = 9;                     // "H264 h264_a: accepted without pulling until NOTACCEPTING=9"
        v.change_on_first_picture = false;
        v.buffer_too_small_hr = kEFail;              // "H264 plain buffer one byte short -> 80004005"
        v.no_buffer_hr = kEFail;                     // "H264 sample with no buffers, picture ready -> 80004005"
        v.no_buffer_drops_picture = true;
        v.multi_buffer_refused = true;               // "H264 sample with two buffers -> 80004005"
        v.regenerate_refused = false;                // "H264 REGENERATE_LAST_OUTPUT -> 00000000 barcode=7"
        v.lock_failure_reported = true;              // "H264 buffer lock fails once -> 80004005"
        v.h264_sample_attributes = true;
        v.untimed_time_zero = true;
        v.quality_advise_fails = true;               // "H264 GetDropMode initial -> 80004005"
        v.set_work_queue_supported = true;           // "H264 SetWorkQueue(STANDARD) -> 00000000"
        v.d3d9_manager_supported = true;             // "calls=QI(dxgi)*2,QI(d3d9),Open"
        v.keeps_failed_manager = true;               // "refs after=2"
        v.d3d_max_held = 12;
        v.d3d_info_display_size = true;
        v.d3d_client_sample_refused = false;
        v.d3d_texture_types_only = false;            // YV12 / IYUV / I420 / YUY2 accepted, then nothing out
        v.d3d_keyed_mutex_outputs_nothing = false;
        v.d3d_array_extra_slices = 7;
        return v;
    }();
    return p;
}

const MftVideoProfile& hevc_profile() {
    static const MftVideoProfile p = [] {
        MftVideoProfile v{};
        v.name = "HEVCDecoder";
        v.codec = vitreo::media::VideoCodec::Hevc;
        // "HEVC QI IID_*": no ICodecAPI and no IMFQualityAdvise, IMFQualityAdvise2 yes.
        v.companions = {MfIface::QualityAdvise2, MfIface::RealTimeClient, MfIface::RealTimeClientEx, MfIface::GetService};
        v.inputs = {MFVideoFormat_HEVC, MFVideoFormat_HEVC_ES};
        v.outputs = {MFVideoFormat_NV12, MFVideoFormat_IYUV, MFVideoFormat_P010, MFVideoFormat_AYUV,
                     MFVideoFormat_YUY2, MFVideoFormat_Y210, MFVideoFormat_Y410};
        // "HEVC hevc_a change 1 available output types -> c00d36b9 count=2 [NV12,IYUV]",
        // "HEVC hevc_main10 change 1 available output types -> c00d36b9 count=3 [P010,NV12,IYUV]".
        v.outputs_after_change_8 = {MFVideoFormat_NV12, MFVideoFormat_IYUV};
        v.outputs_after_change_10 = {MFVideoFormat_P010, MFVideoFormat_NV12, MFVideoFormat_IYUV};
        // "HEVC attrs ...": the five SDK-named items (the five brace GUIDs are
        // undocumented and not reproduced).
        v.attributes = {
            {MF_SA_D3D11_AWARE, 1},
            {CODECAPI_AVDecVideoThumbnailGenerationMode, 0},
            {CODECAPI_AVDecNumWorkerThreads, 0},
            {MF_SA_D3D_AWARE, 1},
            {MF_TRANSFORM_ASYNC, 0},
        };
        v.even_frame_size = false;
        v.size_limited = false;                       // "HEVC SetInputType 16384x16384 -> 00000000"
        v.input_needs_frame_size = true;
        v.nv12_sized_types = true;
        v.h264_type_items = false;
        v.normalise_current_types = false;            // "HEVC input current count -> 4"
        v.invalid_output_hr = kMfEInvalidType;        // "HEVC SetOutputType RGB32 (not listed) -> c00d36bd"
        v.input_needs_output_type = true;             // "HEVC input-only ProcessInput AU 0 -> c00d6d60"
        v.output_status_always_ready = true;
        v.input_info_flags = kMftInputStreamWholeSamples | kMftInputStreamSingleSamplePerBuffer;
        v.input_info_fixed_size = 0;
        v.output_info_yuy2_size = false;
        v.set_output_bounds_supported = false;        // "HEVC unconfigured SetOutputBounds -> 80004001"
        v.null_input_sample_hr = kEPointer;           // "HEVC args ProcessInput NULL sample -> 80004003"
        v.input_no_buffers_hr = kEUnexpected;         // "HEVC args ProcessInput sample with no buffers -> 8000ffff"
        v.null_status_hr = kEPointer;                 // "HEVC args ProcessOutput NULL pdwStatus -> 80004003"
        v.null_sample_checked_first = true;
        v.accept_input_while_draining = false;
        v.max_held_pictures = 0;                      // "HEVC hevc_a: accepted ... NOTACCEPTING=200"
        v.change_on_first_picture = true;
        v.buffer_too_small_hr = kMfEBufferTooSmall;   // "HEVC plain buffer one byte short -> c00d36b1"
        v.no_buffer_hr = kEInvalidArg;                // "HEVC sample with no buffers, picture ready -> 80070057"
        v.no_buffer_drops_picture = false;
        v.multi_buffer_refused = false;               // "HEVC sample with two buffers -> 00000000 ... len0=38016"
        v.regenerate_refused = true;                  // "HEVC REGENERATE_LAST_OUTPUT -> 80070057"
        v.lock_failure_reported = false;              // "HEVC buffer lock fails once -> 00000000"
        v.h264_sample_attributes = false;
        v.untimed_time_zero = false;
        v.quality_advise_fails = false;
        v.set_work_queue_supported = false;           // "HEVC SetWorkQueue(STANDARD) -> 80004001"
        v.d3d9_manager_supported = false;             // "calls=QI(dxgi)*4" -> 80004005
        v.keeps_failed_manager = false;               // "refs after=1"
        v.d3d_max_held = 11;
        v.d3d_info_display_size = false;
        v.d3d_client_sample_refused = true;
        v.d3d_texture_types_only = true;
        v.d3d_keyed_mutex_outputs_nothing = true;
        v.d3d_array_extra_slices = 0;
        return v;
    }();
    return p;
}

}  // namespace vitreo::winapi::mft
