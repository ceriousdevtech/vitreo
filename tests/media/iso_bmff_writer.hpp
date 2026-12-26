// SPDX-License-Identifier: LGPL-2.1-only

/// @file iso_bmff_writer.hpp
/// @brief test-only ISO base media file writer. Writes the files the demuxer
/// tests and the mf_m5_source_probe read where AVAssetWriter cannot express
/// the structure (fragments, sidx, co64, stz2, several sample entries, edit
/// lists, text tracks, rotation matrices, QuickTime PCM).
///
/// Box layouts: ISO/IEC 14496-12 (ftyp 4.3, mvhd 8.2.2, tkhd 8.3.2, edts /
/// elst 8.6.5-8.6.6, mdhd 8.4.2, hdlr 8.4.3, vmhd / smhd / nmhd 12.1-12.3,
/// dinf / dref 8.7.1-8.7.2, stsd 8.5.2, stts 8.6.1.2, ctts 8.6.1.3, stss
/// 8.6.2, stsc 8.7.4, stsz / stz2 8.7.3, stco / co64 8.7.5, mvex / mehd /
/// trex 8.8.1-8.8.3, moof / mfhd / traf / tfhd / trun 8.8.4-8.8.8, tfdt
/// 8.8.12, sidx 8.16.3). Sample entries: 14496-12 12.1.3 / 12.2.3, avcC
/// 14496-15 5.3.3.1, hvcC 14496-15 8.3.3.1, esds 14496-14 5.6 with the
/// ES_Descriptor of 14496-1 7.2.6.5. Vitreo's own code; nothing from Windows.

#pragma once

#include "mf_test_media.hpp"

#include <array>
#include <string>
#include <vector>

namespace vitreo::mediatest {

constexpr u32 fourcc(const char (&s)[5]) {
    return (u32{static_cast<u8>(s[0])} << 24) | (u32{static_cast<u8>(s[1])} << 16) |
           (u32{static_cast<u8>(s[2])} << 8) | u32{static_cast<u8>(s[3])};
}

struct WSample {
    std::vector<u8> data;
    u32 duration{0};       // media timescale
    i32 cts_offset{0};     // composition - decode, media timescale
    bool sync{true};
    u32 entry_index{1};    // stsd entry (1-based); a change starts a new chunk
};

struct WEdit {
    i64 segment_duration{0};  // movie timescale
    i64 media_time{0};        // media timescale, -1 = empty edit
    i32 rate{0x10000};        // 16.16
};

struct WTrack {
    u32 id{1};
    u32 handler{0};  // 'vide' | 'soun' | 'text'
    u32 timescale{30000};
    std::vector<std::vector<u8>> sample_entries;  // whole entry boxes, stsd order
    std::vector<WSample> samples;
    std::vector<WEdit> edits;
    u16 width{0}, height{0};
    std::array<i32, 9> matrix{0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000};
    std::string language{"und"};
    u32 samples_per_chunk{1};
};

struct WOptions {
    u32 major_brand{fourcc("isom")};
    std::vector<u32> compatible{fourcc("isom"), fourcc("iso2"), fourcc("avc1"), fourcc("mp41")};
    bool fragmented{false};
    u32 samples_per_fragment{12};  // per track, the first track's count decides the cut times
    bool sidx{false};
    bool co64{false};
    bool stz2{false};
    bool moov_last{false};
    u32 mvhd_timescale{1000};
    std::array<i32, 9> mvhd_matrix{0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000};
};

/// Structure of a written file (the generator's own facts).
struct WLayout {
    u64 moov_offset{0}, mdat_offset{0};
    u32 fragments{0};
};

[[nodiscard]] std::vector<u8> write_isobmff(const std::vector<WTrack>& tracks, const WOptions& opt,
                                            WLayout* layout = nullptr);

/// Splits an Annex B access unit into NAL units (start codes removed).
[[nodiscard]] std::vector<std::vector<u8>> annexb_nals(const EsStream& es, const AccessUnit& au);
/// 4-byte length-prefixed sample data of an access unit; parameter sets are
/// dropped unless @p keep_parameter_sets (avc3 / hev1 carry them in band).
[[nodiscard]] std::vector<u8> length_prefixed(const EsStream& es, const AccessUnit& au, bool hevc,
                                              bool keep_parameter_sets);
/// The parameter sets of the first key frame: H.264 {SPS, PPS}, HEVC {VPS, SPS, PPS}.
[[nodiscard]] std::vector<std::vector<u8>> first_parameter_sets(const EsStream& es, bool hevc);

[[nodiscard]] std::vector<u8> avcc_payload(const EsStream& es);
[[nodiscard]] std::vector<u8> hvcc_payload(const EsStream& es);
/// ES_Descriptor (14496-1 7.2.6.5) as written inside esds and used as the
/// CoreAudio magic cookie of an AAC format description.
[[nodiscard]] std::vector<u8> es_descriptor(u8 object_type, const std::vector<u8>& dsi, u32 avg_bitrate);

/// Video sample entries (12.1.3 VisualSampleEntry).
[[nodiscard]] std::vector<u8> avc_entry(const EsStream& es, u16 w, u16 h, u32 code /*'avc1' | 'avc3'*/);
[[nodiscard]] std::vector<u8> hevc_entry(const EsStream& es, u16 w, u16 h, u32 code /*'hvc1' | 'hev1'*/);
/// A VisualSampleEntry with no codec box (an unknown code).
[[nodiscard]] std::vector<u8> plain_visual_entry(u32 code, u16 w, u16 h);
/// mp4a with esds (12.2.3 AudioSampleEntry + 14496-14 5.6).
[[nodiscard]] std::vector<u8> mp4a_entry(u8 object_type, const std::vector<u8>& dsi, u16 channels, u32 rate);
/// QuickTime sound sample description version 0 (same 28-byte layout as
/// AudioSampleEntry): 'twos', 'sowt', 'ulaw', 'raw '.
[[nodiscard]] std::vector<u8> pcm_entry(u32 code, u16 channels, u16 bits, u32 rate);
/// 3GPP timed text (3GPP TS 26.245 5.16 TextSampleEntry).
[[nodiscard]] std::vector<u8> tx3g_entry();

/// Video track from an Annex B stream: 30 fps, timescale 30000, 1000 per
/// frame; decode time = decode index, composition offset = (display index
/// + reorder delay - decode index) * 1000, never negative (version 0 ctts).
/// No edit list: the caller adds one.
[[nodiscard]] WTrack video_track(const EsStream& es, u32 id, bool hevc, u32 code, u16 w, u16 h);
/// The reorder delay in frames video_track added to every composition time.
[[nodiscard]] u32 video_reorder_delay(const EsStream& es);
/// AAC track from raw access units (timescale = rate, 1024 per AU).
[[nodiscard]] WTrack aac_track(const EsStream& es, u32 id, u32 rate, u16 channels);

}  // namespace vitreo::mediatest
