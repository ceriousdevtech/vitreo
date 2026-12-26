// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_video_profile.hpp
/// @brief What differs between the in-box H.264 decoder
/// (CLSID_CMSH264DecoderMFT) and the packaged HEVC decoder, as data. Every
/// value cites the recorded row that fixes it (mf_video_mft_probe "<C> ...",
/// mf_m3_decoder_probe "== ..." sections, tests/oracle_data). Behaviour the
/// two share lives in MfVideoDecoderMft.

#pragma once

#include <vitreo/common.hpp>
#include "media/contracts/video_decoder.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"

#include <utility>
#include <vector>

namespace vitreo::winapi::inline mft {

struct MftVideoProfile {
    const char* name;  // log lines ("H264Decoder" / "HEVCDecoder")
    vitreo::media::VideoCodec codec;
    /// Interfaces answered besides IUnknown / IMFTransform ("<C> QI IID_* -> 00000000").
    std::vector<MfIface> companions;
    /// GetInputAvailableType list ("<C> in N MF_MT_SUBTYPE").
    std::vector<MfGuid> inputs;
    /// GetOutputAvailableType after SetInputType ("<C> after input output types").
    std::vector<MfGuid> outputs;
    /// After a STREAM_CHANGE ("== Stream change details ... available output
    /// types"): 8-bit and 10-bit streams.
    std::vector<MfGuid> outputs_after_change_8, outputs_after_change_10;
    /// GetAttributes store, SDK-named items only ("<C> attrs ...").
    std::vector<std::pair<MfGuid, u32>> attributes;

    // ---- type rules ---------------------------------------------------------
    /// H.264: frame sizes rounded up to even ("SetInputType 177x145 ... out 0
    /// MF_MT_FRAME_SIZE u64=178,146"); input size limits (8193x16 refused,
    /// 8192x8192 refused, 8192x4320 / 4320x8192 / 16x4321 accepted).
    bool even_frame_size;
    bool size_limited;
    /// HEVC: MF_MT_FRAME_SIZE required on an input type that has a frame rate
    /// ("HEVC hevc_a input without frame size configure -> c00d36e6"; with
    /// neither: "HEVC SetInputType partial (major+subtype) -> 00000000").
    bool input_needs_frame_size;
    /// HEVC: every output type advertises the NV12 stride and size except
    /// P010 ("HEVC after input out 3 MF_MT_DEFAULT_STRIDE -> u32=176" for
    /// AYUV), sizes w*h*3/2 rounded down ("HEVC 177x145 out 0 ... 38497").
    bool nv12_sized_types;
    /// H.264 output types carry MF_MT_INTERLACE_MODE 7 and MF_MT_VIDEO_ROTATION
    /// 0; HEVC carries MF_MT_VIDEO_NOMINAL_RANGE 2 and MF_MT_ORIGINAL_4CC.
    bool h264_type_items;
    /// H.264 normalises current types like a format-block round trip
    /// ("H264 input current count -> 9": + COMPRESSED 1, DEFAULT_STRIDE 0,
    /// AVG_BIT_ERROR_RATE 0, FIXED_SIZE_SAMPLES 0, ALL_SAMPLES_INDEPENDENT 0;
    /// "output current count -> 13": + COMPRESSED 0, AVG_BIT_ERROR_RATE 0).
    bool normalise_current_types;
    /// SetOutputType with an unlisted subtype ("SetOutputType RGB32 (not listed)").
    u32 invalid_output_hr;

    // ---- state machine (rows "<C> state machine" / "<C> args") --------------
    /// H.264 accepts input with only the input type set ("H264 input-only
    /// ProcessInput AU 0 -> 00000000"); HEVC needs both ("-> c00d6d60").
    bool input_needs_output_type;
    /// HEVC: GetOutputStatus reports MFT_OUTPUT_STATUS_SAMPLE_READY whenever
    /// configured ("HEVC configured GetOutputStatus"); H.264 reports 0.
    bool output_status_always_ready;
    /// H.264 input stream info {flags 0x7, size 4096}; HEVC {0x3, NV12 size}.
    u32 input_info_flags;
    u32 input_info_fixed_size;  // 0: the NV12 size of the input frame size
    /// H.264 output size: the YUY2 size of the frame size (1920x1088 when
    /// unconfigured); HEVC: the current output type's sample size.
    bool output_info_yuy2_size;
    bool set_output_bounds_supported;
    u32 null_input_sample_hr;       // H.264 E_INVALIDARG, HEVC E_POINTER
    u32 input_no_buffers_hr;        // H.264 S_OK (dropped), HEVC E_UNEXPECTED
    u32 null_status_hr;             // H.264 S_OK (ignored), HEVC E_POINTER
    /// HEVC refuses a NULL output sample before anything else ("HEVC
    /// unconfigured ProcessOutput (NULL sample) -> 80070057").
    bool null_sample_checked_first;
    /// H.264 takes input while draining and drains it too ("H264 ProcessInput
    /// AU 8 while draining -> 00000000", "after drain: frames=9"); HEVC refuses
    /// it ("-> c00d36b5").
    bool accept_input_while_draining;
    /// Pictures held before MF_E_NOTACCEPTING while no output format is
    /// negotiated (0: never). "== Queue depth": H.264 refuses the 10th AU fed
    /// without pulling; HEVC accepted 200.
    u32 max_held_pictures;
    /// H.264 reports a STREAM_CHANGE only when the coded size or the display
    /// area differs from the current output type ("H264 h264_b: ... changes=0");
    /// HEVC on every first picture ("HEVC hevc_a: ... change 1").
    bool change_on_first_picture;

    // ---- output buffer rules ("== Output buffers") ---------------------------
    u32 buffer_too_small_hr;        // H.264 E_FAIL, HEVC MF_E_BUFFERTOOSMALL
    u32 no_buffer_hr;               // sample without buffers: H.264 E_FAIL, HEVC E_INVALIDARG
    bool no_buffer_drops_picture;
    bool multi_buffer_refused;      // H.264 E_FAIL with two buffers; HEVC writes buffer 0
    bool regenerate_refused;        // HEVC E_INVALIDARG for REGENERATE_LAST_OUTPUT
    /// A failed Lock / Lock2D: H.264 returns its HRESULT, HEVC returns S_OK;
    /// both drop the picture ("buffer lock fails once").
    bool lock_failure_reported;

    // ---- output samples ("<C> default out N") ---------------------------------
    /// H.264 sets CleanPoint 1, Discontinuity, Interlaced 0, FrameCorruption 0;
    /// HEVC only Interlaced 0.
    bool h264_sample_attributes;
    /// A picture whose input had no time: H.264 time 0 and no duration
    /// ("H264 no sample time out N ... time=0 dur=unset"); HEVC the previous
    /// output's time plus the duration ("HEVC no sample time out 0 ... time=333333").
    bool untimed_time_zero;

    // ---- companions ("== Companions") -------------------------------------------
    bool quality_advise_fails;      // H.264: every IMFQualityAdvise method E_FAIL
    bool set_work_queue_supported;  // H.264 SetWorkQueue S_OK, HEVC E_NOTIMPL
    /// SET_D3D_MANAGER with a manager whose OpenDeviceHandle fails ("== D3D
    /// manager calls"): H.264 tries twice and keeps a reference; HEVC tries
    /// IMFDXGIDeviceManager only.
    bool d3d9_manager_supported;
    bool keeps_failed_manager;

    // ---- D3D11 mode (mf_m4_d3d_video_probe, mf_m7_gpu_probe "== M7 D3D video more", winoracle-gpu) -----
    /// Provided samples held by the client before ProcessOutput waits:
    /// "H264 h264_a hold drain ProcessOutput after 12 outputs: blocks",
    /// "HEVC hevc_a hold ProcessOutput after 11 outputs: blocks"; the same
    /// with MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT 0 / 4 / 16 ("hold min=N").
    u32 d3d_max_held;
    /// GetOutputStreamInfo size in D3D mode: H.264 the YUY2 size of the
    /// output type's frame size ("size=50688" configured 176x144, "4147200"
    /// at 1920x1080, "55296" after the change to 192x144); HEVC the output
    /// type's sample size ("size=38016").
    bool d3d_info_display_size;
    /// HEVC: a client sample in D3D mode is refused before anything else
    /// ("ProcessOutput with a client sample -> 80070057", "client sample after
    /// drain N -> 80070057 sample=client"); H.264 ignores it and hands out a
    /// provided sample ("client sample after drain 1 -> 00000000 sample=other",
    /// nothing due: "-> c00d6d72 sample=client").
    bool d3d_client_sample_refused;
    /// HEVC: only texture subtypes in D3D mode; before the stream the list is
    /// [NV12] ("hevc_main10 before the stream output types -> c00d36b9 count=1
    /// [NV12]"), another subtype is refused ("D3D mode MFVideoFormat_YV12
    /// SetOutputType -> c00d36b9"), P010 is accepted ("SetOutputType(P010
    /// major+subtype+size+rate) before the stream -> 00000000").
    bool d3d_texture_types_only;
    /// HEVC: MF_SA_D3D11_SHARED on the output stream gives no output at all
    /// ("[stream SHARED=1] outputs=0"); H.264 makes keyed-mutex textures.
    bool d3d_keyed_mutex_outputs_nothing;
    /// Extra slices of the D3D11 output array beyond MaxDpbFrames, 0 for a
    /// texture per picture. H.264: one array of MaxDpbFrames + 7 slices
    /// ("h264_a drain texture: 192x144 ... array=23 ... outputs=24
    /// distinct_textures=1", level-limited MaxDpbFrames 16; "h264_1080 ...
    /// 1920x1088 ... array=11", MaxDpbFrames 4); HEVC a texture per picture
    /// ("HEVC hevc_a ... array=1").
    u32 d3d_array_extra_slices;
};

[[nodiscard]] const MftVideoProfile& h264_profile();
[[nodiscard]] const MftVideoProfile& hevc_profile();

}  // namespace vitreo::winapi::mft
