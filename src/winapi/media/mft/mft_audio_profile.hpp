// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_audio_profile.hpp
/// @brief Every recorded difference between the three built-in audio
/// decoder MFTs (AAC CLSID_MSAACDecMFT, MP3 CLSID_CMP3DecMediaObject, MPEG-1/2
/// audio CLSID_CMSMPEGAudDecMFT), as data. Each value cites its row in
/// mft_audio_profile.cpp.
///
/// Contract sources: Learn "AAC Decoder", "MP3 Audio Decoder", "MPEG Audio
/// Decoder", IMFTransform; the recordings mf_audio_mft_probe{64,32}.expected
/// ("AAC *", "MP3 *" sections) and mf_m3_decoder_probe{64,32}.expected
/// ("== MPEG audio", "== MPEG *", "== AAC more", "== MP3 more").

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_object_table.hpp"

#include <utility>
#include <vector>

namespace vitreo::winapi::inline mft {

enum class MftAudioFamily : u8 { Aac, Mp3, Mpeg };

/// Where an output's time comes from (rows "<C> <stream> out N ... time=").
enum class MftAudioTimeModel : u8 {
    /// The latest input time not yet used starts an output; otherwise the
    /// previous output's time plus its frames (MP3, MPEG: "mp3_44s out 1 ...
    /// time=402721" = 261224 + 141497).
    LatestInput,
    /// The time of the frame's own input sample; a frame released by a drain
    /// continues the previous output (AAC raw: "aac_lc48 out 2 ... time=426666"
    /// = AU 2's time, "aac_lc44m out 29 ... time=6733787" = out 28 + 232200).
    OwnUnit,
    /// The time of the input whose frame released this one, less this
    /// output's duration; a drain continues the previous output (AAC ADTS /
    /// LOAS: "aac_lc48.adts out 2 ... time=426667" = 640000 - 213333,
    /// "out 59 ... time=12586666").
    NextUnitLessDuration,
};

/// When a complete encoded frame may be decoded and output.
enum class MftAudioRelease : u8 {
    Immediate,       // MPEG Layer I/II ("MPEG mp2_48s out 0 ... time=0" after AU 0; "before END_OF_STREAM: outputs=6" of 6)
    AfterFirstSync,  // MP3: the first frame after a start or flush waits for the next header
    AfterNextUnit,   // AAC: a frame is output once the next frame has arrived, or by a drain ("before END_OF_STREAM: outputs=5" of 6)
};

/// How long an MFT keeps the input sample ProcessInput gave it, holding a
/// reference on it (mf_m3_fix1_probe "Input holding", "MPEG input holding":
/// "ProcessInput AU 0 -> 00000000 sample refs=2").
enum class MftAudioInputHold : u8 {
    /// AAC, MP3: the sample's data stays in the sample until the next
    /// ProcessOutput takes it into the decoder ("ProcessOutput after AU 0 ->
    /// c00d6d72 AU 0 refs=1"); more input is refused meanwhile ("ProcessInput
    /// AU 2 with AU 1 held -> c00d36b5"). A flush and the MFT's release drop
    /// it; a new input type, SetInputType(NULL) and an input before any type
    /// keep it ("SetInputType with AU 2 in -> 00000000 AU 2 refs=2", "MP3 more
    /// ProcessInput before any type -> 00000000 refs=2", "after flush: refs=1").
    UntilConsumed,
    /// MPEG: the data is taken at once; the sample is kept until the next
    /// ProcessInput or the ProcessOutput that finds nothing left ("MPEG refs
    /// ProcessOutput after AU 0 -> 00000000 AU 0 refs=2", "ProcessInput AU 1
    /// -> ... AU 0 refs=1", "4 AUs pull 4 -> c00d6d72 refs=1").
    UntilExhausted,
};

/// Rounding of frame counts to 100 ns (time and duration).
enum class MftAudioRounding : u8 { Nearest, Floor };
/// Duration of an output: of its own frames, or the difference of the
/// rounded running totals (MP3: "4 frames per sample ... dur=261224 / 261225").
enum class MftAudioDuration : u8 { OwnFrames, RunningDifference };
/// MFSampleExtension_Discontinuity on the outputs.
enum class MftAudioDiscontinuity : u8 {
    None,        // MP3: never set ("disc=-")
    NextOutput,  // AAC: 1 on the output after the one from the flagged input ("post-flush discontinuity out 1 ... disc=1")
    Always,      // MPEG: 0 on every output, 1 on the output of the flagged input ("disc=0", "out 0 ... disc=1")
};

/// The output channel counts GetOutputAvailableType lists, in order, for a
/// stream of N channels ("<C> after input out N").
enum class MftAudioChannelList : u8 {
    NativeThenStereo,  // AAC: N, then 2 when N > 2 ("aac_51 out 0..3": 6, 6, 2, 2)
    NativeThenMono,    // MP3: N, then 1 when N == 2 ("after input out 3 ... ch=1")
    StereoThenMono,    // MPEG: 2, then 1 when N == 1 ("after 24000/1 input out 0 ... ch=2")
};
/// Which listed output types carry MF_MT_AUDIO_CHANNEL_MASK (the others
/// carry MF_MT_AUDIO_PREFER_WAVEFORMATEX = 1 instead).
enum class MftAudioMaskRule : u8 {
    AboveStereo,  // AAC: "aac_51 out 0 ... mask=0x3f prefer_wfx=0", stereo "mask=0x0 prefer_wfx=1"
    FloatOnly,    // MP3: Float "mask=0x3 ... prefer_wfx=0", PCM "mask=0x0 ... prefer_wfx=1"
    Always,       // MPEG: "mask=0x3 ... prefer_wfx=0" on Float and PCM
};

struct MftAudioProfile {
    const char* name;  // UNIMPLEMENTED lines
    MftAudioFamily family;
    std::vector<MfIface> companions;  // QI answers beyond IMFTransform ("<C> QI IID_* -> 00000000")
    /// GetAttributes: false = E_NOTIMPL (MP3); the store's items otherwise.
    bool has_attributes;
    std::vector<std::pair<MfGuid, u32>> attributes;

    // ---- argument and state results ("<C> state machine", "<C> args")
    bool needs_input_type_for_input;   // false: MP3 "unconfigured ProcessInput AU 0 -> 00000000"
    bool needs_types_for_output;       // false: MP3 "unconfigured ProcessOutput (NULL sample) -> c00d6d72"
    u32 null_input_sample_hr;          // "args ProcessInput NULL sample"
    u32 input_no_buffers_hr;           // "args ProcessInput sample with no buffers"
    bool output_status_supported;      // false: MP3 "GetOutputStatus -> 80004001"
    bool input_status_needs_type;      // false: MP3 "unconfigured GetInputStatus -> 00000000"
    bool no_buffer_checked_first;      // MP3: the faulting row's deviation (E_INVALIDARG before any readiness check)

    // ---- stream info ("<C> <state> GetInputStreamInfo / GetOutputStreamInfo")
    bool stream_info_needs_types;      // MP3: c00d6d60 until both types are set
    u32 input_info_flags, input_info_alignment;
    u32 output_info_flags, output_info_alignment;
    u32 output_info_fixed_size;        // AAC 49152 in every state; 0: 1152 frames of the output type (MP3, MPEG)

    // ---- framing and timing ("<C> streaming", "<C> drain flush")
    MftAudioRelease release;           // elementary input (AAC raw access units, MPEG frames)
    MftAudioTimeModel time_model;
    MftAudioRelease transport_release;      // AAC ADTS / LOAS payloads
    MftAudioTimeModel transport_time_model;
    /// MFT_OUTPUT_DATA_BUFFER_INCOMPLETE when a complete frame is still
    /// buffered after an output (MP3 "4 frames per sample ... incomplete=30",
    /// ADTS "incomplete=59"); never for AAC raw ("aac_lc48: incomplete=0")
    /// and MPEG ("mp2_48s 4 frames per sample: incomplete=0").
    bool incomplete_flag;
    bool transport_incomplete_flag;
    /// How long ProcessInput keeps the input sample (with a reference on it).
    MftAudioInputHold input_hold;
    /// Input is refused only while a sample is held, not while an output is
    /// waiting (AAC: MFT_INPUT_STREAM_HOLDS_BUFFERS, "accepted without
    /// pulling until NOTACCEPTING=1"); GetOutputStatus then reports
    /// SAMPLE_READY exactly while a sample is held ("AAC status walk
    /// ProcessInput AU 0 -> ... flags=0x1", "COMMAND_DRAIN -> ... flags=0x0").
    bool refuses_only_while_held;
    MftAudioRounding rounding;
    MftAudioDuration duration;
    MftAudioDiscontinuity discontinuity;
    /// Several decoded frames in one output buffer while they fit (MP3:
    /// "mp3_22m out 0 ... frames=624" = 48 + 576; the DMO face "frames=3552").
    bool pack_frames;
    /// With pack_frames: another frame is added only while at least this many
    /// bytes of the buffer are still free (0: whole frames while they fit).
    /// AAC packs while 49152 bytes (its cbSize) remain (mf_m5_fix_probe "==
    /// Fix AAC multi-frame": a 1 MiB buffer takes the 45 released frames of a
    /// 46-frame ADTS sample, "AAC Float 1MiB out 0 ... len=368640"; a 49152-byte
    /// one takes one, "AAC Float cbSize out 0 ... len=8192"; the reader's
    /// 376840-byte buffer 41, "aac_lc48.aac Float read 0 ... len=335872
    /// max=376840": 40968 bytes left, less than 49152).
    u32 pack_reserve{0};
    /// The ProcessOutput that ends a drain sets MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE
    /// in dwStatus (AAC: mf_m5_fix_probe "out -> c00d6d72 status=0x300";
    /// unrecorded for MP3 / MPEG, which leave it).
    bool drain_end_no_sample{false};
    /// Samples of decoder delay Windows removes at the start and after a
    /// flush ("mp3_44s: frames=45552" = 40 x 1152 - 528); 0 for Layer I/II
    /// and AAC.
    u32 windows_delay_layer3;

    // ---- output types ("<C> after input out N")
    MftAudioChannelList channel_list;
    MftAudioMaskRule mask_rule;
    bool pcm8;  // MP3 lists 8-bit PCM after 16-bit ("after input out 2 ... bits=8")
};

[[nodiscard]] const MftAudioProfile& aac_profile();
[[nodiscard]] const MftAudioProfile& mp3_profile();
[[nodiscard]] const MftAudioProfile& mpeg_audio_profile();

}  // namespace vitreo::winapi::mft
