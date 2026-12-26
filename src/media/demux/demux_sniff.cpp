// SPDX-License-Identifier: LGPL-2.1-only
//
// Content sniffing and demuxer dispatch (media/contracts/demuxer.hpp).
// Signatures: ISO/IEC 14496-12 4.2 (a top-level box at offset 0),
// ISO/IEC 13818-7 6.2.1 (ADTS syncword 0xFFF, layer 00), ISO/IEC 11172-3
// 2.4.2.3 (two consecutive MPEG audio frame headers), RIFF WAVE
// (mmreg.h / Multimedia Programming Interface and Data Specifications 1.0),
// each after an optional ID3v2 tag (id3v2.4.0-structure 3.1) for the audio
// elementary streams.

#include "media/contracts/demuxer.hpp"

#include "media/codec/aac_config.hpp"
#include "media/codec/mpeg_audio.hpp"
#include "media/demux/byte_reader.hpp"
#include "media/demux/audio_demuxers.hpp"
#include "media/demux/isobmff_demuxer.hpp"

#include <array>

namespace vitreo::media {

namespace {

bool read_exact(IByteSource& src, u64 at, std::span<u8> out) {
    usize got = 0;
    const DemuxStatus st = src.read_at(at, out, got);
    return (st == DemuxStatus::Ok || st == DemuxStatus::EndOfData) && got == out.size();
}

bool is_isobmff(IByteSource& src) {
    demux::Box b;
    const auto len = src.length();
    if (demux::next_box(src, 0, len ? *len : ~0ull, b) != DemuxStatus::Ok) return false;
    switch (b.type) {
        case demux::fourcc("ftyp"): case demux::fourcc("moov"): case demux::fourcc("mdat"):
        case demux::fourcc("free"): case demux::fourcc("skip"): case demux::fourcc("wide"):
        case demux::fourcc("pnot"):
            return true;
        default:
            return false;
    }
}

bool is_adts(IByteSource& src, u64 at) {
    u8 h[9];
    if (!read_exact(src, at, h)) return false;
    auto a = codec::parse_adts(h);
    if (!a || a->frame_length < 7) return false;
    u8 n[9];
    if (!read_exact(src, at + a->frame_length, n)) return true;  // a single frame
    return codec::parse_adts(n).has_value();
}

bool is_mpeg_audio(IByteSource& src, u64 at) {
    std::array<u8, 4> h{};
    if (!read_exact(src, at, h)) return false;
    auto a = codec::parse_mpeg_audio_header(h);
    if (!a || !a->frame_bytes) return false;
    std::array<u8, 4> n{};
    if (!read_exact(src, at + a->frame_bytes, n)) return false;
    auto b = codec::parse_mpeg_audio_header(n);
    return b && b->version == a->version && b->layer == a->layer && b->sample_rate == a->sample_rate;
}

}  // namespace

ContainerKind sniff_container(IByteSource& src) {
    u8 riff[12];
    if (read_exact(src, 0, riff) && riff[0] == 'R' && riff[1] == 'I' && riff[2] == 'F' && riff[3] == 'F' &&
        riff[8] == 'W' && riff[9] == 'A' && riff[10] == 'V' && riff[11] == 'E')
        return ContainerKind::Wave;
    if (is_isobmff(src)) return ContainerKind::IsoBmff;
    const u64 id3 = demux::id3v2_size(src, 0);
    if (is_adts(src, id3)) return ContainerKind::Adts;
    if (is_mpeg_audio(src, id3)) return ContainerKind::MpegAudio;
    return ContainerKind::Unknown;
}

DemuxStatus open_demuxer(ContainerKind kind, IByteSource& src, std::unique_ptr<IDemuxer>& out) {
    switch (kind) {
        case ContainerKind::IsoBmff: return demux::open_isobmff(src, out);
        case ContainerKind::Adts: return demux::open_adts(src, out);
        case ContainerKind::MpegAudio: return demux::open_mpeg_audio(src, out);
        case ContainerKind::Wave: return demux::open_wave(src, out);
        default: return DemuxStatus::Unsupported;
    }
}

}  // namespace vitreo::media
