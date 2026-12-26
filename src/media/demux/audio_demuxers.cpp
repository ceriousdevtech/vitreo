// SPDX-License-Identifier: LGPL-2.1-only
//
// ADTS, MPEG audio and RIFF WAVE demuxers (see audio_demuxers.hpp).
//
// Recorded facts they reproduce (tests/media/test_audio_demux.cpp cites the
// rows): frame times are frame_index * hns(samples per frame) with the
// per-frame value truncated ("aac_lc48.aac #1 time=9813318" = 46 * 213333;
// "mp3_44s.mp3 #1 time=4963256" = 19 * 261224); MPEG audio durations are
// (end of audio - start of audio) * 8 / bitrate unless a VBRI header or a
// "Xing" (not "Info") header gives the frame count ("mp3_xing.mp3
// MF_PD_DURATION 10709375" = 17135 * 8 / 128000 with an Info header;
// "mp3_vbri.mp3 ... 10448979" = 40 frames); a VBRI or Xing header marks the
// stream variable-bitrate (MF_PD_AUDIO_ISVARIABLEBITRATE); the tag frame
// itself stays in the packets.

#include "media/demux/audio_demuxers.hpp"

#include "media/codec/aac_config.hpp"
#include "media/codec/mpeg_audio.hpp"
#include "media/demux/byte_reader.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace vitreo::media::demux {

namespace {

bool read_exact(IByteSource& src, u64 at, std::span<u8> out) {
    usize got = 0;
    const DemuxStatus st = src.read_at(at, out, got);
    return (st == DemuxStatus::Ok || st == DemuxStatus::EndOfData) && got == out.size();
}

struct Frame {
    u64 offset{0};
    u32 size{0};
    i64 pts{0}, dur{0};
};

/// A demuxer over a precomputed frame index (one track).
class FrameDemuxer final : public IDemuxer {
public:
    FrameDemuxer(IByteSource& src, ContainerInfo info, std::vector<Frame> frames)
        : m_src(src), m_info(std::move(info)), m_frames(std::move(frames)) {
        m_info.tracks[0].sample_count = static_cast<u32>(m_frames.size());
    }
    const ContainerInfo& info() const override { return m_info; }
    DemuxStatus read(u32 track, Packet& out) override {
        if (track != 0) return DemuxStatus::OutOfRange;
        if (m_next >= m_frames.size()) return DemuxStatus::EndOfData;
        const Frame& f = m_frames[m_next];
        out = Packet{};
        out.data.resize(f.size);
        usize got = 0;
        const DemuxStatus st = m_src.read_at(f.offset, out.data, got);
        if (st != DemuxStatus::Ok && st != DemuxStatus::EndOfData) return st;
        if (got < f.size) {
            m_next = m_frames.size();
            return DemuxStatus::EndOfData;
        }
        out.track = 0;
        out.pts_hns = f.pts;
        out.file_offset = f.offset;
        out.dts_hns = f.pts;
        out.duration_hns = f.dur;
        out.key = true;
        out.discontinuity = m_discontinuity;
        m_discontinuity = false;
        ++m_next;
        return DemuxStatus::Ok;
    }
    DemuxStatus seek(i64 hns) override {
        if (hns < 0 || (m_info.duration_hns && hns > m_info.duration_hns)) return DemuxStatus::OutOfRange;
        usize k = 0;
        for (usize i = 0; i < m_frames.size(); ++i)
            if (m_frames[i].pts <= hns) k = i;
        // A position at or after the end of the last frame (exactly the
        // duration) delivers nothing: "== Source state machine -- pcm16.wav"
        // (0.5 s file) "seek 0.5 s stream 0: MEStreamSeeked[.. 5000000]
        // MEEndOfStream".
        if (m_frames.empty() || hns >= m_frames.back().pts + m_frames.back().dur) k = m_frames.size();
        m_next = k;
        m_discontinuity = true;
        return DemuxStatus::Ok;
    }
    DemuxStatus nearest_key_frames(i64 hns, i64& previous, i64& next) override {
        if (m_frames.empty() || hns < 0) return DemuxStatus::OutOfRange;
        usize k = 0;
        for (usize i = 0; i < m_frames.size(); ++i)
            if (m_frames[i].pts <= hns) k = i;
        previous = m_frames[k].pts;
        next = k + 1 < m_frames.size() ? m_frames[k + 1].pts : previous;
        return DemuxStatus::Ok;
    }

private:
    IByteSource& m_src;
    ContainerInfo m_info;
    std::vector<Frame> m_frames;
    usize m_next{0};
    bool m_discontinuity{true};
};

/// Frames past this count are not indexed (a bound on the index allocation).
constexpr usize kMaxFrames = 1u << 24;

}  // namespace

u64 id3v2_size(IByteSource& src, u64 at) {
    u8 h[10];
    if (!read_exact(src, at, h)) return 0;
    // id3v2.4.0-structure 3.1: "ID3", version < 0xFF, revision < 0xFF, syncsafe size.
    if (h[0] != 'I' || h[1] != 'D' || h[2] != '3' || h[3] == 0xFF || h[4] == 0xFF) return 0;
    if ((h[6] | h[7] | h[8] | h[9]) & 0x80) return 0;
    const u64 body = (u64{h[6]} << 21) | (u64{h[7]} << 14) | (u64{h[8]} << 7) | h[9];
    return 10 + body + ((h[3] >= 4 && (h[5] & 0x10)) ? 10 : 0);
}

// ------------------------------------------------------------------ ADTS

DemuxStatus open_adts(IByteSource& src, std::unique_ptr<IDemuxer>& out) {
    const auto len = src.length();
    u64 at = id3v2_size(src, 0);
    std::vector<Frame> frames;
    std::optional<codec::AdtsHeader> first;
    u64 bytes = 0;
    while (frames.size() < kMaxFrames) {
        u8 h[9];
        usize got = 0;
        const DemuxStatus st = src.read_at(at, h, got);
        if (st != DemuxStatus::Ok && st != DemuxStatus::EndOfData) return st;
        if (got < 7) break;
        auto a = codec::parse_adts(std::span<const u8>(h, got));
        if (!a || a->frame_length < a->header_size) break;
        if (len && at + a->frame_length > *len) break;  // a cut last frame
        if (!first) first = a;
        else if (a->sr_index != first->sr_index) break;  // not this stream
        Frame f;
        f.offset = at;
        f.size = a->frame_length;
        frames.push_back(f);
        bytes += a->frame_length;
        at += a->frame_length;
    }
    if (!first || frames.empty()) return DemuxStatus::InvalidFormat;
    ContainerInfo info;
    info.kind = ContainerKind::Adts;
    TrackInfo t;
    t.id = 1;
    t.kind = TrackKind::Audio;
    const auto asc = codec::asc_from_adts(*first);
    t.codec_config = codec::build_asc(asc);
    t.object_type = static_cast<u8>(first->profile + 1);
    t.sample_rate = asc.sample_rate;
    t.channels = codec::aac_channel_count(first->channel_config);
    t.block_align = 1;
    t.timescale = t.sample_rate;
    const i64 per = ticks_to_hns(1024ll * first->raw_blocks, t.sample_rate);
    for (usize i = 0; i < frames.size(); ++i) {
        frames[i].pts = static_cast<i64>(i) * per;
        frames[i].dur = per;
    }
    t.duration_hns = static_cast<i64>(frames.size()) * per;
    if (t.duration_hns) t.avg_bytes_per_sec = static_cast<u32>(bytes * 10'000'000 / static_cast<u64>(t.duration_hns));
    t.avg_bitrate = u64{t.avg_bytes_per_sec} * 8;
    info.duration_hns = t.duration_hns;
    info.tracks.push_back(std::move(t));
    out = std::make_unique<FrameDemuxer>(src, std::move(info), std::move(frames));
    return DemuxStatus::Ok;
}

// ------------------------------------------------------------------ MPEG audio

namespace {

std::optional<codec::MpegAudioHeader> header_at(IByteSource& src, u64 at) {
    std::array<u8, 4> h{};
    if (!read_exact(src, at, h)) return std::nullopt;
    return codec::parse_mpeg_audio_header(h);
}

// Side information size (11172-3 2.4.1.7; 13818-3 2.4.1.7 for LSF).
u32 side_info_size(const codec::MpegAudioHeader& h) {
    if (h.layer != 3) return 0;
    if (h.version == 1) return h.channels == 1 ? 17 : 32;
    return h.channels == 1 ? 9 : 17;
}

struct VbrInfo {
    bool tag_frame{false};
    bool xing{false}, info{false}, vbri{false};
    u32 frames{0};
    u32 delay{0}, padding{0};
};

VbrInfo parse_vbr(IByteSource& src, u64 at, const codec::MpegAudioHeader& h) {
    VbrInfo v;
    std::vector<u8> f(h.frame_bytes);
    if (!read_exact(src, at, f)) return v;
    ByteReader x(f);
    x.seek(4 + side_info_size(h));
    const u32 tag = x.be32();
    if (tag == fourcc("Xing") || tag == fourcc("Info")) {
        v.tag_frame = true;
        v.xing = tag == fourcc("Xing");
        v.info = !v.xing;
        const u32 flags = x.be32();
        if (flags & 1) v.frames = x.be32();
        if (flags & 2) x.skip(4);
        if (flags & 4) x.skip(100);
        if (flags & 8) x.skip(4);
        // LAME extension (9-byte version string, then the tag fields; delay
        // and padding are 12 bits each at offset 21 of the extension).
        if (x.has(24)) {
            const auto ext = x.bytes(24);
            if (ext[0] == 'L' && ext[1] == 'A' && ext[2] == 'M' && ext[3] == 'E') {
                v.delay = (u32{ext[21]} << 4) | (ext[22] >> 4);
                v.padding = ((u32{ext[22]} & 0x0F) << 8) | ext[23];
            }
        }
        return v;
    }
    // VBRI: always 32 bytes after the header (Fraunhofer layout).
    ByteReader y(f);
    y.seek(4 + 32);
    if (y.be32() == fourcc("VBRI")) {
        v.tag_frame = true;
        v.vbri = true;
        y.skip(2 + 2 + 2 + 4);  // version, delay, quality, bytes
        v.frames = y.be32();
    }
    return v;
}

}  // namespace

DemuxStatus open_mpeg_audio(IByteSource& src, std::unique_ptr<IDemuxer>& out) {
    const auto len = src.length();
    const u64 start = id3v2_size(src, 0);
    u64 end = len ? *len : ~0ull;
    if (len && *len >= start + 128) {
        u8 t[3];
        if (read_exact(src, *len - 128, t) && t[0] == 'T' && t[1] == 'A' && t[2] == 'G') end = *len - 128;
        // APEv2 footer (32 bytes, "APETAGEX") before the ID3v1 tag.
        u8 ape[32];
        if (end >= start + 32 && read_exact(src, end - 32, ape) && !std::memcmp(ape, "APETAGEX", 8)) {
            const u32 size = u32{ape[12]} | (u32{ape[13]} << 8) | (u32{ape[14]} << 16) | (u32{ape[15]} << 24);
            const bool header = ape[23] & 0x80;
            const u64 total = u64{size} + (header ? 32 : 0);
            if (total <= end - start) end -= total;
        }
    }
    auto h0 = header_at(src, start);
    if (!h0 || !h0->frame_bytes) return DemuxStatus::InvalidFormat;
    if (h0->bitrate == 0) return DemuxStatus::Unsupported;  // free format
    const VbrInfo vbr = parse_vbr(src, start, *h0);
    // A Xing / Info / VBRI frame is delivered like any other frame
    // ("mp3_xing.mp3 #0 len=7940": the 417-byte Info frame and 18 frames).
    u64 at = start;
    std::vector<Frame> frames;
    while (frames.size() < kMaxFrames && at < end) {
        auto h = header_at(src, at);
        if (!h || !h->frame_bytes || h->version != h0->version || h->layer != h0->layer ||
            h->sample_rate != h0->sample_rate)
            break;
        if (at + h->frame_bytes > end) break;
        Frame f;
        f.offset = at;
        f.size = h->frame_bytes;
        frames.push_back(f);
        at += h->frame_bytes;
    }
    if (frames.empty()) return DemuxStatus::InvalidFormat;
    const i64 per = ticks_to_hns(h0->samples, h0->sample_rate);
    for (usize i = 0; i < frames.size(); ++i) {
        frames[i].pts = static_cast<i64>(i) * per;
        frames[i].dur = per;
    }
    ContainerInfo info;
    info.kind = ContainerKind::MpegAudio;
    info.variable_bitrate = vbr.xing || vbr.vbri;
    TrackInfo t;
    t.id = 1;
    t.kind = TrackKind::Audio;
    t.sample_rate = h0->sample_rate;
    t.channels = h0->channels;
    t.block_align = 1;
    t.timescale = h0->sample_rate;
    t.data_offset = start;
    t.format_tag = h0->layer == 3 ? 0x55 : 0x50;  // WAVE_FORMAT_MPEGLAYER3 / WAVE_FORMAT_MPEG (mmreg.h)
    t.encoder_delay = vbr.delay;
    t.encoder_padding = vbr.padding;
    const u64 audio_end = frames.back().offset + frames.back().size;
    if ((vbr.xing || vbr.vbri) && vbr.frames) {
        t.duration_hns = ticks_to_hns(static_cast<i64>(vbr.frames) * h0->samples, h0->sample_rate);
        // Recorded: a Xing / Info frame counts as audio bytes ("mp3_xing.mp3
        // MF_PD_AUDIO_ENCODING_BITRATE u32=128000" = 17135 bytes over the
        // Info frame count), a VBRI frame does not ("mp3_vbri.mp3 u32=127997"
        // = 17135 - 417 bytes over the VBRI frame count).
        const u64 audio_start = vbr.vbri ? start + h0->frame_bytes : start;
        t.avg_bitrate =
            t.duration_hns ? (audio_end - audio_start) * 8 * 10'000'000 / static_cast<u64>(t.duration_hns) : 0;
    } else {
        t.avg_bitrate = h0->bitrate;
        t.duration_hns = static_cast<i64>(static_cast<__int128>(audio_end - start) * 8 * 10'000'000 / h0->bitrate);
    }
    t.avg_bytes_per_sec = static_cast<u32>(t.avg_bitrate / 8);
    info.duration_hns = t.duration_hns;
    info.tracks.push_back(std::move(t));
    out = std::make_unique<FrameDemuxer>(src, std::move(info), std::move(frames));
    return DemuxStatus::Ok;
}

// ------------------------------------------------------------------ WAVE

DemuxStatus open_wave(IByteSource& src, std::unique_ptr<IDemuxer>& out) {
    u8 riff[12];
    if (!read_exact(src, 0, riff)) return DemuxStatus::InvalidFormat;
    if (!std::memcmp(riff, "RF64", 4)) return DemuxStatus::Unsupported;
    if (std::memcmp(riff, "RIFF", 4) || std::memcmp(riff + 8, "WAVE", 4)) return DemuxStatus::InvalidFormat;
    const auto len = src.length();
    u64 end = 8 + (u64{riff[4]} | (u64{riff[5]} << 8) | (u64{riff[6]} << 16) | (u64{riff[7]} << 24));
    if (len && end > *len) end = *len;  // a RIFF size longer than the file
    std::vector<u8> fmt;
    u64 data_at = 0, data_size = 0;
    bool have_data = false;
    for (u64 at = 12; at + 8 <= end;) {
        u8 h[8];
        if (!read_exact(src, at, h)) break;
        const u64 size = u64{h[4]} | (u64{h[5]} << 8) | (u64{h[6]} << 16) | (u64{h[7]} << 24);
        if (!std::memcmp(h, "fmt ", 4) && fmt.empty()) {
            if (size < 16 || size > 4096) return DemuxStatus::InvalidFormat;
            fmt.resize(static_cast<usize>(size));
            if (!read_exact(src, at + 8, fmt)) return DemuxStatus::InvalidFormat;
        } else if (!std::memcmp(h, "data", 4)) {
            data_at = at + 8;
            data_size = size;
            if (data_at + data_size > end) data_size = end - std::min(end, data_at);  // longer than the file
            have_data = true;
            break;
        }
        at += 8 + size + (size & 1);  // RIFF pad byte
    }
    if (fmt.empty() || !have_data) return DemuxStatus::InvalidFormat;
    ByteReader r(fmt);
    TrackInfo t;
    t.id = 1;
    t.kind = TrackKind::Audio;
    t.format_tag = r.le16();
    t.channels = r.le16();
    t.sample_rate = r.le32();
    t.avg_bytes_per_sec = r.le32();
    t.block_align = r.le16();
    t.bits_per_sample = fmt.size() >= 16 ? r.le16() : 0;
    if (!t.channels || !t.block_align || !t.sample_rate || !t.avg_bytes_per_sec) return DemuxStatus::InvalidFormat;
    if (t.format_tag == 0xFFFE) {
        // WAVEFORMATEXTENSIBLE: cbSize >= 22, Samples, dwChannelMask, SubFormat (Data1 = the tag).
        const u16 cb = r.le16();
        if (cb < 22 || fmt.size() < 40) return DemuxStatus::InvalidFormat;
        r.skip(2);
        t.channel_mask = r.le32();
        t.format_tag = static_cast<u16>(r.le32());
    }
    t.float_pcm = t.format_tag == 3;
    t.codec_config = fmt;
    t.timescale = t.sample_rate;
    t.avg_bitrate = u64{t.avg_bytes_per_sec} * 8;
    // Spans: block-aligned 0.1 s of data (at least one block).
    const u64 span = std::max<u64>(t.block_align, (t.avg_bytes_per_sec / 10) / t.block_align * t.block_align);
    std::vector<Frame> frames;
    const u64 usable = data_size / t.block_align * t.block_align;
    for (u64 o = 0; o < usable && frames.size() < kMaxFrames; o += span) {
        Frame f;
        f.offset = data_at + o;
        f.size = static_cast<u32>(std::min(span, usable - o));
        f.pts = static_cast<i64>(static_cast<__int128>(o) * 10'000'000 / t.avg_bytes_per_sec);
        const i64 next = static_cast<i64>(static_cast<__int128>(o + f.size) * 10'000'000 / t.avg_bytes_per_sec);
        f.dur = next - f.pts;
        frames.push_back(f);
    }
    if (frames.empty()) return DemuxStatus::InvalidFormat;
    t.duration_hns = static_cast<i64>(static_cast<__int128>(usable) * 10'000'000 / t.avg_bytes_per_sec);
    ContainerInfo info;
    info.kind = ContainerKind::Wave;
    info.duration_hns = t.duration_hns;
    info.tracks.push_back(std::move(t));
    out = std::make_unique<FrameDemuxer>(src, std::move(info), std::move(frames));
    return DemuxStatus::Ok;
}

}  // namespace vitreo::media::demux
