// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_audio_profile.hpp"

#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mft/mft_constants.hpp"

namespace vitreo::winapi::inline mft {

using namespace mft;

const MftAudioProfile& aac_profile() {
    static const MftAudioProfile p = [] {
        MftAudioProfile a{};
        a.name = "AACDecoder";
        a.family = MftAudioFamily::Aac;
        a.companions = {MfIface::Attributes};  // "AAC QI IID_IMFAttributes -> 00000000", every other QI 80004002
        a.has_attributes = true;
        // "AAC attrs count -> 00000000 3" and its three rows.
        a.attributes = {{CODECAPI_AVDecAudioDualMono, 0}, {MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE, 0},
                        {CODECAPI_AVDecAudioDualMonoReproMode, 1}};
        a.needs_input_type_for_input = true;   // "AAC unconfigured ProcessInput AU 0 -> c00d6d60"
        a.needs_types_for_output = true;       // "AAC input-only ProcessOutput (NULL sample) -> c00d6d60"
        a.null_input_sample_hr = kEInvalidArg; // "AAC args ProcessInput NULL sample -> 80070057"
        a.input_no_buffers_hr = kSOk;          // "AAC args ProcessInput sample with no buffers -> 00000000"
        a.output_status_supported = true;      // "AAC configured GetOutputStatus -> 00000000 0"
        a.input_status_needs_type = true;      // "AAC unconfigured GetInputStatus -> c00d6d60 0"
        a.no_buffer_checked_first = false;     // "AAC args ProcessOutput sample with no buffers -> c00d6d72"
        a.stream_info_needs_types = false;     // "AAC unconfigured GetInputStreamInfo -> 00000000 ..."
        // "flags=MFT_INPUT_STREAM_WHOLE_SAMPLES|..._SINGLE_SAMPLE_PER_BUFFER|..._FIXED_SAMPLE_SIZE|..._MftAudioInputHold::UntilConsumed;  // "MP3 refs ProcessInput AU 2 with AU 1 held -> c00d36b5"_BUFFERS size=0 lookahead=0 align=0"
        a.input_info_flags = kMftInputStreamWholeSamples | kMftInputStreamSingleSamplePerBuffer |
                             kMftInputStreamFixedSampleSize | kMftInputStreamHoldsBuffers;
        a.input_info_alignment = 0;
        a.output_info_flags = kMftOutputStreamWholeSamples;  // "flags=MFT_OUTPUT_STREAM_WHOLE_SAMPLES size=49152 align=0"
        a.output_info_alignment = 0;
        a.output_info_fixed_size = 49152;
        // One output per access unit, one frame behind the input ("AAC before
        // END_OF_STREAM: outputs=5" after 6 AUs, "before flush: outputs=7" after 8).
        a.release = MftAudioRelease::AfterNextUnit;
        a.time_model = MftAudioTimeModel::OwnUnit;  // "aac_lc48 out 2 ... time=426666", "aac_lc44m out 29 ... time=6733787"
        a.transport_release = MftAudioRelease::AfterNextUnit;
        a.transport_time_model = MftAudioTimeModel::NextUnitLessDuration;  // "aac_lc48.adts out 2 ... time=426667"
        a.incomplete_flag = false;            // "aac_lc48: ... incomplete=0"
        a.transport_incomplete_flag = true;   // "aac_lc48.adts: ... incomplete=59"
        a.input_hold = MftAudioInputHold::UntilConsumed;  // "AAC refs ProcessInput AU 0 -> 00000000 sample refs=2"
        a.refuses_only_while_held = true;     // "AAC aac_lc48: accepted without pulling until NOTACCEPTING=1"
        a.rounding = MftAudioRounding::Nearest;        // "aac_he2_48 out 0 ... dur=426667"
        a.duration = MftAudioDuration::OwnFrames;      // ADTS "dur=213333" on every output
        a.discontinuity = MftAudioDiscontinuity::NextOutput;  // "AAC post-flush discontinuity out 1 ... disc=1"
        a.pack_frames = true;      // mf_m5_fix_probe "AAC Float 1MiB out 0 ... len=368640" (45 frames)
        a.pack_reserve = 49152;    // while a cbSize remains free ("AAC Float cbSize out N ... len=8192")
        a.drain_end_no_sample = true;  // "AAC Float cbSize out -> c00d6d72 status=0x300" after COMMAND_DRAIN
        a.windows_delay_layer3 = 0;
        a.channel_list = MftAudioChannelList::NativeThenStereo;
        a.mask_rule = MftAudioMaskRule::AboveStereo;
        a.pcm8 = false;  // "AAC after input out 1 -> ... PCM ... bits=16", "output available 2 -> c00d36b9"
        return a;
    }();
    return p;
}

const MftAudioProfile& mp3_profile() {
    static const MftAudioProfile p = [] {
        MftAudioProfile a{};
        a.name = "MP3Decoder";
        a.family = MftAudioFamily::Mp3;
        // "MP3 QI IID_IMediaObject -> 00000000", "MP3 QI IID_IPropertyStore -> 00000000".
        a.companions = {MfIface::MediaObject, MfIface::PropertyStore};
        a.has_attributes = false;               // "MP3 GetAttributes -> 80004001"
        a.needs_input_type_for_input = false;   // "MP3 unconfigured ProcessInput AU 0 -> 00000000"
        a.needs_types_for_output = false;       // "MP3 unconfigured ProcessOutput (NULL sample) -> c00d6d72"
        a.null_input_sample_hr = kEPointer;     // "MP3 args ProcessInput NULL sample -> 80004003"
        a.input_no_buffers_hr = kEUnexpected;   // "MP3 args ProcessInput sample with no buffers -> 8000ffff"
        a.output_status_supported = false;      // "MP3 * GetOutputStatus -> 80004001 0"
        a.input_status_needs_type = false;      // "MP3 unconfigured GetInputStatus -> 00000000 MFT_INPUT_STATUS_ACCEPT_DATA"
        a.no_buffer_checked_first = true;       // "MP3 args ProcessOutput sample with no buffers: exception" (deviation)
        a.stream_info_needs_types = true;       // "MP3 input-only GetInputStreamInfo -> c00d6d60"
        a.input_info_flags = 0;                 // "MP3 configured GetInputStreamInfo -> ... flags=0 size=0 lookahead=0 align=1"
        a.input_info_alignment = 1;
        a.output_info_flags = 0;                // "MP3 configured GetOutputStreamInfo -> ... flags=0 size=9216 align=1"
        a.output_info_alignment = 1;
        a.output_info_fixed_size = 0;           // 9216 = 1152 frames of Float stereo
        a.release = MftAudioRelease::AfterFirstSync;  // "mp3_44s out 0 ... time=261224": AU 0 waits for AU 1's header
        a.time_model = MftAudioTimeModel::LatestInput;
        a.transport_release = a.release;
        a.transport_time_model = a.time_model;
        a.incomplete_flag = a.transport_incomplete_flag = true;  // "mp3_44s 4 frames per sample: ... incomplete=30"
        a.input_hold = MftAudioInputHold::UntilConsumed;  // "MP3 refs ProcessInput AU 2 with AU 1 held -> c00d36b5"
        a.refuses_only_while_held = false;
        a.rounding = MftAudioRounding::Nearest;       // "out 0 ... dur=141497" (624 frames = 141496.6)
        a.duration = MftAudioDuration::RunningDifference;  // "4 frames per sample out 2 ... dur=261225"
        a.discontinuity = MftAudioDiscontinuity::None;     // "disc=-" on every MP3 output
        a.pack_frames = true;                          // "mp3_22m out 0 ... frames=624"
        a.windows_delay_layer3 = 528;                  // "mp3_44s: outputs=40 frames=45552"
        a.channel_list = MftAudioChannelList::NativeThenMono;
        a.mask_rule = MftAudioMaskRule::FloatOnly;
        a.pcm8 = true;
        return a;
    }();
    return p;
}

const MftAudioProfile& mpeg_audio_profile() {
    static const MftAudioProfile p = [] {
        MftAudioProfile a{};
        a.name = "MPEGAudioDecoder";
        a.family = MftAudioFamily::Mpeg;
        a.companions = {MfIface::Attributes};  // "MPEG QI IID_IMFAttributes -> 00000000"
        a.has_attributes = true;
        // "MPEG attrs count -> 00000000 3" and its rows.
        a.attributes = {{CODECAPI_AVDecAudioDualMono, 2}, {CODECAPI_AVDecCommonMeanBitRate, 0},
                        {CODECAPI_AVDecAudioDualMonoReproMode, 1}};
        a.needs_input_type_for_input = true;    // "MPEG unconfigured ProcessInput AU 0 -> c00d6d60"
        a.needs_types_for_output = true;        // "MPEG input-only ProcessOutput (NULL sample) -> c00d6d60"
        a.null_input_sample_hr = kEInvalidArg;  // "MPEG args ProcessInput NULL sample -> 80070057"
        a.input_no_buffers_hr = kEUnexpected;   // "MPEG args ProcessInput sample with no buffers -> 8000ffff"
        a.output_status_supported = true;       // "MPEG configured GetOutputStatus -> 00000000 0"
        a.input_status_needs_type = true;       // "MPEG unconfigured GetInputStatus -> c00d6d60 0"
        a.no_buffer_checked_first = false;      // "MPEG args ProcessOutput sample with no buffers -> c00d6d72"
        a.stream_info_needs_types = false;      // "MPEG unconfigured GetInputStreamInfo -> 00000000 ..."
        a.input_info_flags = 0;                 // "latency=0 flags=0 size=0 lookahead=0 align=0"
        a.input_info_alignment = 0;
        a.output_info_flags = kMftOutputStreamWholeSamples;  // "flags=MFT_OUTPUT_STREAM_WHOLE_SAMPLES size=0 align=0"
        a.output_info_alignment = 0;
        a.output_info_fixed_size = 0;           // "configured ... size=9216", 0 before the output type
        a.release = MftAudioRelease::Immediate; // "MPEG configured ProcessOutput (NULL sample) -> 80070057" after AU 0
        a.time_model = MftAudioTimeModel::LatestInput;
        a.transport_release = a.release;
        a.transport_time_model = a.time_model;
        a.incomplete_flag = a.transport_incomplete_flag = false;  // "mp2_48s 4 frames per sample: ... incomplete=0"
        a.input_hold = MftAudioInputHold::UntilExhausted;  // "MPEG refs ProcessOutput after AU 0 -> 00000000 AU 0 refs=2"
        a.refuses_only_while_held = false;
        a.rounding = MftAudioRounding::Floor;   // "mp1_44s out 0 ... dur=87074" (384 frames = 87074.8)
        a.duration = MftAudioDuration::RunningDifference;
        a.discontinuity = MftAudioDiscontinuity::Always;  // "disc=0", "post-flush discontinuity out 0 ... disc=1"
        a.pack_frames = false;  // one frame per output even in a 1 MiB buffer ("MPEG more 4 AUs pull 0..3 -> 00000000")
        // No Layer III row for this decoder; the MP3 decoder's recorded delay.
        a.windows_delay_layer3 = 528;
        a.channel_list = MftAudioChannelList::StereoThenMono;
        a.mask_rule = MftAudioMaskRule::Always;
        a.pcm8 = false;  // "MPEG after input output available 2 -> c00d36b9"
        return a;
    }();
    return p;
}

}  // namespace vitreo::winapi::mft
