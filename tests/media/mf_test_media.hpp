// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_test_media.hpp
/// @brief in-tree test media. Every stream the decoder tests and the M3
/// winoracle probe feed is made here, on the Mac, at test time: video and AAC
/// with VideoToolbox / AudioToolbox encoders, MPEG audio Layer I/II/III
/// frames written from ISO/IEC 11172-3 and 13818-3. Nothing is committed and
/// nothing comes from Windows.
///
/// Every video frame carries its frame index as a luma barcode in the top 16
/// rows: 8 blocks of 16x16 at x = 16 + 16*i, Y 235 where bit i is set, else
/// Y 16, chroma 128 in that band (the M0 generator's convention, so M0 and M3
/// rows describe the same pictures). Key frames are forced every 12 frames.
/// Streams are 30/1 fps: PTS = n * 333333 hns.

#pragma once

#include <vitreo/common.hpp>

#include <memory>
#include <string>
#include <vector>

namespace vitreo::mediatest {

/// One access unit in decode order.
struct AccessUnit {
    usize offset{0}, size{0};
    i64 pts{0}, dts{0};
    bool key{false};
};

/// An elementary stream: Annex B video (parameter sets in band before every
/// key frame), raw AAC access units (config = AudioSpecificConfig), ADTS or
/// LOAS AAC, or MPEG audio frames.
struct EsStream {
    std::string name;
    std::vector<u8> bytes;
    std::vector<AccessUnit> aus;
    std::vector<u8> config;
    /// Video: the encoder's CMFormatDescriptionRef (CFRetained); audio: the
    /// encoder's CMAudioFormatDescriptionRef. The AVAssetWriter recipes
    /// (mf_test_containers.mm) hand it to AVAssetWriterInput as the format hint.
    std::shared_ptr<const void> platform_format;
    /// AAC: the encoder's magic cookie (ES_Descriptor) and frames per packet.
    std::vector<u8> cookie;
    u32 frames_per_packet{0};
};

enum class TestCodec : u8 { H264, Hevc };

struct VideoSpec {
    const char* name;
    TestCodec codec;
    u32 width, height, frames;
    bool reorder, vui, main10;
    /// The decode order (display indices, decode_order's format) the M3
    /// recordings were made over ("== Media ... order="). VideoToolbox's
    /// encoder does not always choose the same B-frame structure (it varies
    /// under CPU load), so make_video re-encodes until it gets this one;
    /// nullptr: any structure (the benchmark streams).
    const char* gop{nullptr};
};

struct AudioSpec {
    const char* name;
    u32 format;  // kAudioFormatMPEG4AAC / _HE / _HE_V2
    u32 rate;
    u16 channels;
    u32 aus;
    bool per_channel_tones;  // channel k carries a 300*(k+1) Hz tone, else 1000 Hz on all
};

/// M0's eight streams (h264_a, h264_b, h264_1080, h264_vui, hevc_a, hevc_b,
/// hevc_1080, hevc_main10) followed by the benchmark streams, which are only
/// generated when asked for by name.
const std::vector<VideoSpec>& video_specs();
const std::vector<AudioSpec>& audio_specs();
[[nodiscard]] const VideoSpec* find_video_spec(const std::string& name);

[[nodiscard]] EsStream make_video(const VideoSpec& s, int variant = 0);
/// a then b, b's timestamps shifted by pts_offset.
[[nodiscard]] EsStream concat_streams(const EsStream& a, const EsStream& b, i64 pts_offset, std::string name);
[[nodiscard]] EsStream make_aac(const AudioSpec& s, int variant = 0);
/// ISO/IEC 13818-7 6.2 ADTS framing (no CRC) of a raw AAC stream.
[[nodiscard]] EsStream to_adts(const EsStream& raw);
/// ISO/IEC 14496-3 1.7.3 LOAS AudioSyncStream, one AudioMuxElement(1) per
/// access unit, each carrying its StreamMuxConfig (useSameStreamMux = 0).
[[nodiscard]] EsStream to_loas(const EsStream& raw);

/// MPEG audio streams (Layer I/II/III, MPEG-1 and MPEG-2 LSF) of silent
/// frames written from the spec: mp3_44s, mp3_22m, mp2_48s, mp1_44s, mp2_24m.
[[nodiscard]] EsStream make_mpeg_audio(const std::string& name);

/// 4096 bytes of LCG noise (the M0 "garbage.bin" recipe).
[[nodiscard]] EsStream make_garbage(int variant = 0);

/// The luma value the generator wrote at (x, y) of a frame (8-bit scale).
[[nodiscard]] u8 source_luma(const VideoSpec& s, u32 frame, u32 x, u32 y, int variant = 0);

/// Reads the frame-index barcode from a luma plane (8-bit, or P010 16-bit
/// little-endian with the value in the high bits). -1 when unreadable.
[[nodiscard]] int read_barcode(const u8* y, i64 pitch, u32 width, bool p010);

/// The distinct SPS geometries of a video stream in bitstream order, joined
/// by "; ": H.264 "WxH MBs frame_mbs_only=F crop=l,r,t,b", HEVC
/// "WxH conf=l,r,t,b" (H.264 7.3.2.1.1, HEVC 7.3.2.2.1). Empty when an SPS
/// cannot be parsed.
[[nodiscard]] std::string sps_geometry(const EsStream& s, TestCodec codec);

/// Decode-order frame indices (pts / 333333 per AU for video, AU index for
/// audio), space separated.
[[nodiscard]] std::string decode_order(const EsStream& s, bool video);

/// Every stream by name (generated once per process; VT encoding is the
/// slow part). Names: the video specs, h264_change, hevc_change,
/// hevc_main10_change, the audio specs, aac_lc48.adts, aac_lc48.loas, the
/// MPEG audio streams and "garbage". Aborts on an unknown name.
[[nodiscard]] const EsStream& cached(const std::string& name);

/// Names cached() knows, excluding the benchmark streams.
[[nodiscard]] std::vector<std::string> manifest_names();

/// Writes <name>.es, <name>.idx ("offset size pts dts key" per AU, then
/// "cfg <hex>" when the stream has a config) and <name>.order for every
/// manifest stream, plus garbage.bin.
[[nodiscard]] bool write_manifest(const std::string& dir, int variant);

/// The D3D-mode streams (720p / 1080p, 30 AUs), not in the manifest.
[[nodiscard]] std::vector<std::string> m7_stream_names();

/// write_manifest's files for @p names only.
[[nodiscard]] bool write_streams(const std::string& dir, const std::vector<std::string>& names, int variant);

}  // namespace vitreo::mediatest
