// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfsrc/mf_source_types.hpp"

#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"

namespace vitreo::winapi::inline mfsrc {

namespace {

using vitreo::media::ContainerKind;
using vitreo::media::TrackKind;
using namespace mfconv;
namespace g = mfguid;

constexpr u32 fourcc(const char (&s)[5]) {
    return (u32{static_cast<u8>(s[0])} << 24) | (u32{static_cast<u8>(s[1])} << 16) |
           (u32{static_cast<u8>(s[2])} << 8) | u32{static_cast<u8>(s[3])};
}

/// {XXXXXXXX-0000-0010-8000-00AA00389B71}: the audio / video subtype of a
/// format tag or FOURCC (Learn "Audio Subtype GUIDs", "Video Subtype GUIDs").
MfGuid base_subtype(u32 data1) {
    return mf_guid(data1, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
}
/// MFMPEG4Format_Base with Data1 = the sample entry code (Learn "MPEG-4
/// File Source": an entry with no MF subtype).
MfGuid mpeg4_base(u32 code) {
    MfGuid gd = mfsrc::MFMPEG4Format_Base;
    gd.data1 = code;
    return gd;
}

// MediaFoundation enum values (mfobjects.h).
constexpr u32 kInterlaceProgressive = 2;          // MFVideoInterlace_Progressive
constexpr u32 kInterlaceMixed = 7;                // MFVideoInterlace_MixedInterlaceOrProgressive
constexpr u32 kNominalRange16_235 = 2;            // MFNominalRange_16_235

void put_le16(std::vector<u8>& b, u32 v) {
    b.push_back(static_cast<u8>(v));
    b.push_back(static_cast<u8>(v >> 8));
}
void put_le32(std::vector<u8>& b, u32 v) {
    put_le16(b, v & 0xFFFF);
    put_le16(b, v >> 16);
}

/// HEAACWAVEINFO after its WAVEFORMATEX (mmreg.h): wPayloadType,
/// wAudioProfileLevelIndication, wStructType (0: AudioSpecificConfig
/// follows), wReserved1, dwReserved2; then the AudioSpecificConfig. This is
/// MF_MT_USER_DATA of an AAC type (Learn "AAC Media Types"; recorded "blob
/// len=14 tail12+in-file").
std::vector<u8> heaac_user_data(u32 payload, u32 profile, const std::vector<u8>& asc) {
    std::vector<u8> b;
    put_le16(b, payload);
    put_le16(b, profile);
    put_le16(b, 0);
    put_le16(b, 0);
    put_le32(b, 0);
    b.insert(b.end(), asc.begin(), asc.end());
    return b;
}

/// MPEGLAYER3WAVEFORMAT after its WAVEFORMATEX (mmreg.h): wID, fdwFlags,
/// nBlockSize, nFramesPerBlock, nCodecDelay (12 bytes, recorded "blob
/// len=12"). Learn MPEGLAYER3WAVEFORMAT: wID MPEGLAYER3_ID_MPEG, block size
/// 144 * bitrate / sample rate (MPEG-1 Layer III frame bytes without
/// padding), one frame per block, codec delay 1393 when it is not known.
std::vector<u8> mp3_user_data(u32 bitrate, u32 rate) {
    std::vector<u8> b;
    put_le16(b, 1);  // MPEGLAYER3_ID_MPEG
    put_le32(b, 0);  // MPEGLAYER3_FLAG_PADDING_ISO
    put_le16(b, rate ? static_cast<u32>(u64{144} * bitrate / rate) : 0);
    put_le16(b, 1);
    put_le16(b, 1393);
    return b;
}

bool is_avc(u32 code) {
    return code == fourcc("avc1") || code == fourcc("avc3") || code == fourcc("avc2") || code == fourcc("avc4");
}
bool is_hevc(u32 code) { return code == fourcc("hvc1") || code == fourcc("hev1"); }
bool is_qt_pcm(u32 code) {
    return code == fourcc("twos") || code == fourcc("sowt") || code == fourcc("raw ") || code == fourcc("NONE") ||
           code == 0 || code == fourcc("in24") || code == fourcc("in32") || code == fourcc("fl32") ||
           code == fourcc("fl64") || code == fourcc("lpcm");
}

Items mp4_video(const vitreo::media::TrackInfo& t) {
    Items it;
    put_guid(it, g::MF_MT_MAJOR_TYPE, g::MFMediaType_Video);
    put_pair(it, g::MF_MT_FRAME_SIZE, t.width, t.height);
    if (t.avg_bitrate) put_u32(it, g::MF_MT_AVG_BITRATE, static_cast<u32>(t.avg_bitrate));
    put_blob(it, mfsrc::MF_MT_MPEG4_SAMPLE_DESCRIPTION, t.sample_description);
    put_u32(it, mfsrc::MF_MT_MPEG4_CURRENT_SAMPLE_ENTRY, t.current_entry);
    put_u32(it, mfsrc::MF_MT_VIDEO_ROTATION, static_cast<u32>(t.rotation_degrees));
    if (t.fps_num) put_pair(it, g::MF_MT_FRAME_RATE, t.fps_num, t.fps_den);
    const u32 code = t.entry_code;
    const bool avc = is_avc(code), hevc = is_hevc(code);
    if (!avc && !hevc) {
        // "unknown_entry.mp4 ... MF_MT_SUBTYPE guid=unnamed" = {78797a31-767a-...}
        // (mf_m5_rawguid_probe "== Raw unknown_entry.mp4").
        put_guid(it, g::MF_MT_SUBTYPE, mpeg4_base(code));
        return it;
    }
    put_guid(it, g::MF_MT_SUBTYPE, avc ? mft::MFVideoFormat_H264 : mft::MFVideoFormat_HEVC);
    // mf_m5_rawguid_probe: MF_MT_AM_FORMAT_TYPE = FORMAT_MPEG2Video for both.
    put_guid(it, g::MF_MT_AM_FORMAT_TYPE, g::FORMAT_MPEG2Video);
    if (!t.sequence_header.empty()) put_blob(it, g::MF_MT_MPEG_SEQUENCE_HEADER, t.sequence_header);
    put_u32(it, mfsrc::MF_NALU_LENGTH_SET, 1);
    put_u32(it, g::MF_MT_SAMPLE_SIZE, 1);
    // Profile and level from the decoder configuration record (ISO/IEC
    // 14496-15: avcC AVCProfileIndication / AVCLevelIndication at bytes 1 / 3;
    // hvcC general_profile_idc in byte 1 bits 0-4, general_level_idc byte 12).
    const auto& c = t.codec_config;
    if (avc) {
        if (c.size() >= 4) {
            put_u32(it, g::MF_MT_MPEG2_PROFILE, c[1]);
            put_u32(it, g::MF_MT_MPEG2_LEVEL, c[3]);
        }
        put_pair(it, g::MF_MT_PIXEL_ASPECT_RATIO, t.par_num, t.par_den);
        put_u32(it, g::MF_MT_INTERLACE_MODE, kInterlaceMixed);
        put_u32(it, mfsrc::MF_PROGRESSIVE_CODING_CONTENT, 1);  // recorded on every H.264 type
    } else {
        if (c.size() >= 13) {
            put_u32(it, g::MF_MT_MPEG2_PROFILE, c[1] & 0x1F);
            put_u32(it, g::MF_MT_MPEG2_LEVEL, c[12]);
        }
        // "== Source hevc.mp4": progressive, studio range, a display aperture
        // over the whole frame (MFVideoArea: two MFOffset, then cx, cy).
        put_u32(it, g::MF_MT_INTERLACE_MODE, kInterlaceProgressive);
        put_u32(it, g::MF_MT_VIDEO_NOMINAL_RANGE, kNominalRange16_235);
        std::vector<u8> area;
        put_le32(area, 0);
        put_le32(area, 0);
        put_le32(area, t.width);
        put_le32(area, t.height);
        put_blob(it, g::MF_MT_MINIMUM_DISPLAY_APERTURE, std::move(area));
    }
    return it;
}

Items mp4_audio(const vitreo::media::TrackInfo& t) {
    Items it;
    put_guid(it, g::MF_MT_MAJOR_TYPE, g::MFMediaType_Audio);
    put_u32(it, g::MF_MT_AUDIO_NUM_CHANNELS, t.channels);
    put_u32(it, g::MF_MT_AUDIO_SAMPLES_PER_SECOND, t.sample_rate);
    put_blob(it, mfsrc::MF_MT_MPEG4_SAMPLE_DESCRIPTION, t.sample_description);
    put_u32(it, mfsrc::MF_MT_MPEG4_CURRENT_SAMPLE_ENTRY, t.current_entry);
    put_u32(it, g::MF_MT_AUDIO_PREFER_WAVEFORMATEX, 1);
    const u32 code = t.entry_code;
    if (code == fourcc("mp4a")) {
        // esds objectTypeIndication 0x40 (14496-3) / 0x66-0x68 (13818-7):
        // AAC; 0x69 / 0x6B (13818-3 / 11172-3): MPEG audio (Learn "MPEG-4
        // File Source"; recorded mp3_in.mp4 "MFAudioFormat_MP3").
        const bool mp3 = t.object_type == 0x69 || t.object_type == 0x6B;
        put_u32(it, g::MF_MT_AVG_BITRATE, static_cast<u32>(t.avg_bitrate));
        put_u32(it, g::MF_MT_AUDIO_AVG_BYTES_PER_SECOND, static_cast<u32>(t.avg_bitrate / 8));
        put_u32(it, g::MF_MT_AUDIO_BLOCK_ALIGNMENT, 1);
        put_guid(it, g::MF_MT_AM_FORMAT_TYPE, g::FORMAT_WaveFormatEx);
        put_u32(it, g::MF_MT_FIXED_SIZE_SAMPLES, 1);
        put_u32(it, g::MF_MT_SAMPLE_SIZE, 1);
        put_u32(it, g::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
        if (mp3) {
            put_guid(it, g::MF_MT_SUBTYPE, mft::MFAudioFormat_MP3);
            put_blob(it, g::MF_MT_USER_DATA, mp3_user_data(static_cast<u32>(t.avg_bitrate), t.sample_rate));
        } else {
            put_guid(it, g::MF_MT_SUBTYPE, g::MFAudioFormat_AAC);
            put_u32(it, g::MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            put_u32(it, g::MF_MT_AAC_PAYLOAD_TYPE, 0);                     // raw AAC
            put_u32(it, g::MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0);  // recorded 0
            put_blob(it, g::MF_MT_USER_DATA, heaac_user_data(0, 0, t.codec_config));
        }
        return it;
    }
    put_u32(it, g::MF_MT_AUDIO_BITS_PER_SAMPLE, t.bits_per_sample);
    put_u32(it, g::MF_MT_AUDIO_BLOCK_ALIGNMENT, t.block_align);
    put_u32(it, g::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
    if (is_qt_pcm(code)) {
        // QuickTime PCM is delivered little-endian (Learn "MPEG-4 File
        // Source": twos / NONE converted), Float for fl32 / fl64.
        put_guid(it, g::MF_MT_SUBTYPE, t.float_pcm ? g::MFAudioFormat_Float : g::MFAudioFormat_PCM);
        put_u32(it, g::MF_MT_AUDIO_AVG_BYTES_PER_SECOND, t.sample_rate * t.block_align);
        return it;
    }
    if (t.format_tag != 0) {
        // ulaw / alaw / ADPCM entries: the WAVE format tag subtype (recorded
        // ulaw.mov "base-tag-7"), with the entry's bitrate.
        // G.711 (ulaw / alaw): 8 bits per sample per channel (ITU-T G.711).
        const u64 bitrate = t.avg_bitrate ? t.avg_bitrate : u64{t.sample_rate} * t.channels * t.bits_per_sample;
        put_guid(it, g::MF_MT_SUBTYPE, base_subtype(t.format_tag));
        put_u32(it, g::MF_MT_AVG_BITRATE, static_cast<u32>(bitrate));
        put_u32(it, g::MF_MT_AUDIO_AVG_BYTES_PER_SECOND, static_cast<u32>(bitrate / 8));
        return it;
    }
    put_guid(it, g::MF_MT_SUBTYPE, mpeg4_base(code));
    return it;
}

Items adts_audio(const vitreo::media::TrackInfo& t) {
    // "== Source aac_lc48.aac": nine attributes, payload type 1 (ADTS),
    // profile 0xFE ("no audio profile specified", Learn "AAC Media Types").
    Items it;
    put_guid(it, g::MF_MT_MAJOR_TYPE, g::MFMediaType_Audio);
    put_guid(it, g::MF_MT_SUBTYPE, g::MFAudioFormat_AAC);
    put_u32(it, g::MF_MT_AUDIO_NUM_CHANNELS, t.channels);
    put_u32(it, g::MF_MT_AUDIO_SAMPLES_PER_SECOND, t.sample_rate);
    put_u32(it, g::MF_MT_AUDIO_AVG_BYTES_PER_SECOND, t.avg_bytes_per_sec);
    put_u32(it, g::MF_MT_AUDIO_BLOCK_ALIGNMENT, 1);
    put_u32(it, g::MF_MT_AAC_PAYLOAD_TYPE, 1);
    put_u32(it, g::MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0xFE);
    put_blob(it, g::MF_MT_USER_DATA, heaac_user_data(1, 0xFE, t.codec_config));
    return it;
}

Items mpeg_audio(const vitreo::media::TrackInfo& t) {
    // "== Source mp3_44s.mp3": eight attributes.
    Items it;
    put_guid(it, g::MF_MT_MAJOR_TYPE, g::MFMediaType_Audio);
    put_guid(it, g::MF_MT_SUBTYPE, mft::MFAudioFormat_MP3);
    put_u32(it, g::MF_MT_AUDIO_NUM_CHANNELS, t.channels);
    put_u32(it, g::MF_MT_AUDIO_SAMPLES_PER_SECOND, t.sample_rate);
    put_u32(it, g::MF_MT_AUDIO_AVG_BYTES_PER_SECOND, t.avg_bytes_per_sec);
    put_u32(it, g::MF_MT_AUDIO_BLOCK_ALIGNMENT, 1);
    put_u32(it, g::MF_MT_AUDIO_PREFER_WAVEFORMATEX, 1);
    put_blob(it, g::MF_MT_USER_DATA, mp3_user_data(static_cast<u32>(t.avg_bitrate), t.sample_rate));
    return it;
}

Items wave_audio(const vitreo::media::TrackInfo& t) {
    // MFInitMediaTypeFromWaveFormatEx of the fmt chunk (recorded: extensible
    // 5.1 without MF_MT_AUDIO_PREFER_WAVEFORMATEX, mp3.wav / ima_adpcm.wav
    // with their format bytes as MF_MT_USER_DATA "in-file").
    Items it;
    // A 16-byte PCMWAVEFORMAT fmt chunk is a WAVEFORMATEX with cbSize 0.
    std::vector<u8> wfx = t.codec_config;
    if (wfx.size() == 16) wfx.insert(wfx.end(), {0, 0});
    if (wfx.size() >= 18 && items_from_wave_format(wfx.data(), static_cast<u32>(wfx.size()), it) == 0) return it;
    return {};
}

}  // namespace

MfContainerProfile mf_container_profile(const vitreo::media::ContainerInfo& info) {
    MfContainerProfile p;
    p.kind = info.kind;
    // Recorded for every file: CAN_SEEK | CAN_PAUSE | DOES_NOT_USE_NETWORK.
    p.characteristics = mfsrc::kMfMediaSourceCanSeek | mfsrc::kMfMediaSourceCanPause |
                        mfsrc::kMfMediaSourceDoesNotUseNetwork;
    switch (info.kind) {
        case ContainerKind::IsoBmff: {
            const u32 b = info.major_brand;
            bool video = false;
            for (const auto& t : info.tracks) video |= t.kind == TrackKind::Video;
            if (b == fourcc("qt  ")) p.mime = u"video/quicktime";        // pcm_twos.mov (audio only too)
            else if ((b >> 8) == (fourcc("3gp ") >> 8)) p.mime = u"video/3gpp";   // clip.3gp
            else if ((b >> 8) == (fourcc("3g2 ") >> 8)) p.mime = u"video/3gpp2";
            else p.mime = video ? u"video/mp4" : u"audio/mp4";            // a.m4a, adts_in.mp4: audio/mp4
            break;
        }
        case ContainerKind::Adts:
            p.mime = u"audio/vnd.dlna.adts";
            p.sets_current_type = false;  // "== Source aac_lc48.aac": "sd 0 current -> c00d36b6 none"
            break;
        case ContainerKind::MpegAudio: p.mime = u"audio/mpeg"; break;
        case ContainerKind::Wave:
            p.mime = u"audio/wav";
            p.sets_current_type = false;  // "== Source pcm16.wav": "sd 0 current -> c00d36b6 none"
            break;
        default: break;
    }
    return p;
}

std::vector<u32> mf_stream_order(const vitreo::media::ContainerInfo& info) {
    std::vector<u32> out;
    for (u32 i = 0; i < info.tracks.size(); ++i)
        if (info.tracks[i].kind == TrackKind::Audio) out.push_back(i);
    for (u32 i = 0; i < info.tracks.size(); ++i)
        if (info.tracks[i].kind == TrackKind::Video) out.push_back(i);
    return out;
}

Items mf_track_type_items(const vitreo::media::ContainerInfo& info, const vitreo::media::TrackInfo& t) {
    switch (info.kind) {
        case ContainerKind::IsoBmff: return t.kind == TrackKind::Video ? mp4_video(t) : mp4_audio(t);
        case ContainerKind::Adts: return adts_audio(t);
        case ContainerKind::MpegAudio: return mpeg_audio(t);
        case ContainerKind::Wave: return wave_audio(t);
        default: return {};
    }
}

Items mf_pd_items(const vitreo::media::ContainerInfo& info, const MfContainerProfile& profile, std::optional<u64> file_size,
                  const std::optional<std::vector<u8>>& last_modified) {
    Items it;
    put_u64(it, mfsrc::MF_PD_DURATION, static_cast<u64>(info.duration_hns));
    if (file_size) put_u64(it, mfsrc::MF_PD_TOTAL_FILE_SIZE, *file_size);
    Item mime;
    mime.key = mfsrc::MF_PD_MIME_TYPE;
    mime.vt = 31;  // VT_LPWSTR
    mime.str = profile.mime;
    it.push_back(std::move(mime));
    const vitreo::media::TrackInfo* a = info.tracks.empty() ? nullptr : &info.tracks[0];
    switch (info.kind) {
        case ContainerKind::Adts:
        case ContainerKind::Wave:
            if (a) put_u32(it, mfsrc::MF_PD_AUDIO_ENCODING_BITRATE, static_cast<u32>(a->avg_bitrate));
            break;
        case ContainerKind::MpegAudio:
            if (a) put_u32(it, mfsrc::MF_PD_AUDIO_ENCODING_BITRATE, static_cast<u32>(a->avg_bitrate));
            put_u32(it, mfsrc::MF_PD_AUDIO_ISVARIABLEBITRATE, info.variable_bitrate ? 1u : 0u);
            if (last_modified) put_blob(it, mfsrc::MF_PD_LAST_MODIFIED_TIME, *last_modified);
            break;
        default: break;
    }
    return it;
}

Items mf_sd_items(const vitreo::media::ContainerInfo& info, const vitreo::media::TrackInfo& t) {
    Items it;
    bool gapless = false;
    if (info.kind == ContainerKind::IsoBmff) gapless = t.has_gapless_info;
    // WAVE: uncompressed formats (recorded pcm16/pcm8/pcm24/float32/ext51/
    // odd_chunks, not ima_adpcm / mp3.wav).
    if (info.kind == ContainerKind::Wave)
        gapless = t.format_tag == 1 || t.format_tag == 3 || t.format_tag == 0xFFFE;
    if (gapless) {
        put_u32(it, mfsrc::MF_SD_AUDIO_ENCODER_DELAY, t.encoder_delay);
        put_u32(it, mfsrc::MF_SD_AUDIO_ENCODER_PADDING, t.encoder_padding);
    }
    return it;
}

MfSamplePolicy mf_sample_policy(const vitreo::media::ContainerInfo& info, const vitreo::media::TrackInfo& t) {
    MfSamplePolicy p;
    switch (info.kind) {
        case ContainerKind::Adts:
            p.group_hns = 10'000'000;
            p.clean = MfSamplePolicy::Clean::Never;
            p.discontinuity = false;
            break;
        case ContainerKind::MpegAudio:
            p.group_hns = 5'000'000;
            p.clean = MfSamplePolicy::Clean::FirstOnly;
            p.discontinuity = false;
            break;
        case ContainerKind::Wave:
            p.discontinuity = false;
            break;
        case ContainerKind::IsoBmff:
            p.split_nal_units = t.kind == TrackKind::Video && t.nalu_length_size != 0 &&
                                (is_avc(t.entry_code) || is_hevc(t.entry_code));
            break;
        default: break;
    }
    return p;
}

}  // namespace vitreo::winapi::mfsrc
