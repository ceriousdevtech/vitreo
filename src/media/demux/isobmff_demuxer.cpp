// SPDX-License-Identifier: LGPL-2.1-only
//
// ISO base media file demuxer (see isobmff_demuxer.hpp).
//
// Box layouts: ISO/IEC 14496-12 (mvhd 8.2.2, tkhd 8.3.2, elst 8.6.6, mdhd
// 8.4.2, hdlr 8.4.3, stsd 8.5.2, stts 8.6.1.2, ctts 8.6.1.3, stss 8.6.2,
// stsz / stz2 8.7.3, stsc 8.7.4, stco / co64 8.7.5, mvex / mehd / trex
// 8.8.1-8.8.3, moof / mfhd / traf / tfhd / trun 8.8.4-8.8.8, tfdt 8.8.12),
// VisualSampleEntry / AudioSampleEntry 12.1.3 / 12.2.3 (QuickTime sound
// description versions 1 and 2 add 16 / 36 bytes), avcC 14496-15 5.3.3.1,
// hvcC 14496-15 8.3.3.1, esds 14496-14 5.6 holding the ES_Descriptor of
// 14496-1 7.2.6.5.
//
// What the in-box MPEG-4 source does with them, from mf_m5_source_probe
// over Vitreo's own files (the rows each rule reproduces are in
// tests/media/test_isobmff_demux.cpp):
//  * times: each tick value is converted to 100 ns separately and truncated;
//    presentation = hns(decode) + hns(composition offset).
//  * an edit list of one entry is not applied (av.mp4: media_time 40 of
//    600, first video time 666666); a list of several entries maps media
//    time to presentation time per segment, leading empty edits do not
//    delay the start, later empty edits leave a gap (elst.mp4 first time 0;
//    gap.mp4 audio continues at 16400000 after a 1 s empty edit). A decode
//    time mapped below zero is 0.
//  * MFSampleExtension_DecodeTimestamp is present when the decode time
//    differs from the presentation time (av.mp4 #3 and elst.mp4 #0 have none).
//  * video durations of a track with composition offsets are the distance to
//    the next picture in presentation order (av.mp4 #0 333334, #3 333332);
//    other durations, and every duration in a fragmented file, are
//    hns(sample duration) (frag.mp4 video 333333, v1080.mp4 333333).
//  * stz2 sample size boxes are refused (stz2.mp4: resolution fails E_FAIL).
//  * NAL-framed video (avc1 / hvc1 and the in-band avc3 / hev1) is delivered
//    with 4-byte start codes; sync samples of the out-of-band entries carry
//    the Annex B parameter sets (MF_MT_MPEG_SEQUENCE_HEADER) first
//    (av.mp4 #0 3452 bytes in the file, 3473 delivered with a 21-byte header);
//    H.264 parameter sets take 3-byte start codes there, HEVC ones 4, and the
//    header is always the first sample entry's.
//  * uncompressed audio (QuickTime PCM entries) is delivered one chunk per
//    sample (pcm_twos.mov: 24 samples for 24 chunks of 1024 frames); 16-bit
//    big-endian PCM ('twos') is delivered little-endian (Learn "MPEG-4 File
//    Source").
//  * a sample that ends past the end of the file ends its track
//    (trunc_mdat.mp4).

#include "media/demux/isobmff_demuxer.hpp"

#include <cctype>

#include "media/demux/byte_reader.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <numeric>

namespace vitreo::media::demux {

namespace {

// The in-box source refuses compact sample sizes (mf_m5_source_probe
// "== Source stz2.mp4": resolve -> 80004005); the parser is kept for the
// day a recording says otherwise.
constexpr bool kAcceptStz2 = false;

// ------------------------------------------------------------------ in-memory boxes

struct MemBox {
    u32 type{0};
    std::span<const u8> body;
};

/// Children of an in-memory box body; stops at the first malformed header
/// and reports it through @p bad.
std::vector<MemBox> children(std::span<const u8> b, bool& bad) {
    std::vector<MemBox> out;
    usize at = 0;
    while (at + 8 <= b.size()) {
        ByteReader r(b.subspan(at));
        u64 size = r.be32();
        const u32 type = r.be32();
        usize hdr = 8;
        if (size == 1) {
            size = r.be64();
            hdr = 16;
            if (r.fail()) { bad = true; break; }
        } else if (size == 0) {
            size = b.size() - at;
        }
        if (type == fourcc("uuid")) hdr += 16;
        if (size < hdr || size > b.size() - at) {
            bad = true;
            break;
        }
        out.push_back({type, b.subspan(at + hdr, static_cast<usize>(size) - hdr)});
        at += static_cast<usize>(size);
    }
    return out;
}

const MemBox* child(const std::vector<MemBox>& v, u32 type) {
    for (const auto& c : v)
        if (c.type == type) return &c;
    return nullptr;
}

// ------------------------------------------------------------------ track state

struct Sample {
    u64 offset{0};
    u32 size{0};
    i64 dts{0};       // media ticks
    i64 cts{0};       // composition offset, media ticks
    u32 duration{0};  // media ticks
    bool sync{true};
    u32 entry{0};     // 0-based
    u32 chunk{0};
    bool run_start{false};  // first sample of a track run (fragmented files)
};

struct Edit {
    i64 segment_duration{0};  // movie ticks
    i64 media_time{0};        // media ticks, -1 = empty
    i32 rate{0x10000};
};

struct Trak {
    u64 tkhd_duration{0};  ///< tkhd duration, movie timescale (the edited presentation length)
    TrackInfo info;
    u32 handler{0};
    std::vector<std::vector<u8>> entries;  // each sample entry box (header included)
    std::vector<Sample> samples;
    std::vector<Edit> edits;
    bool has_ctts{false};
    bool pcm{false};
    u32 trex_entry{1}, trex_duration{0}, trex_size{0}, trex_flags{0};
    i64 next_fragment_dts{0};
    // presentation (compute_times)
    std::vector<i64> pts, dts, dur;
    std::vector<u8> presented;
    usize next{0};
    bool discontinuity{true};
};

i32 rotation_of(const std::array<i32, 9>& m) {
    // 16.16 a, b, c, d (14496-12 6.2.2): 90 = (0, 1, -1, 0).
    const i32 a = m[0], b = m[1], c = m[3], d = m[4];
    if (a == 0 && b == 0x10000 && c == -0x10000 && d == 0) return 90;
    if (a == -0x10000 && b == 0 && c == 0 && d == -0x10000) return 180;
    if (a == 0 && b == -0x10000 && c == 0x10000 && d == 0) return 270;
    return 0;
}

bool is_pcm_entry(u32 code) {
    switch (code) {
        case fourcc("twos"): case fourcc("sowt"): case fourcc("raw "): case fourcc("NONE"): case 0:
        case fourcc("ulaw"): case fourcc("alaw"): case fourcc("in24"): case fourcc("in32"): case fourcc("fl32"):
        case fourcc("fl64"): case fourcc("lpcm"):
            return true;
        default:
            return false;
    }
}

bool is_nal_entry(u32 code) {
    return code == fourcc("avc1") || code == fourcc("avc3") || code == fourcc("hvc1") || code == fourcc("hev1") ||
           code == fourcc("avc2") || code == fourcc("avc4");
}

// 14496-1 8.3.3 sizeOfInstance.
bool descr_len(ByteReader& r, usize& len) {
    len = 0;
    for (int i = 0; i < 4; ++i) {
        const u8 b = r.u8_();
        if (r.fail()) return false;
        len = (len << 7) | (b & 0x7F);
        if (!(b & 0x80)) return true;
    }
    return true;
}

void parse_esds(std::span<const u8> body, TrackInfo& t) {
    ByteReader r(body);
    r.skip(4);  // version, flags
    if (r.u8_() != 0x03) return;
    usize n = 0;
    if (!descr_len(r, n)) return;
    r.skip(2);  // ES_ID
    const u8 flags = r.u8_();
    if (flags & 0x80) r.skip(2);
    if (flags & 0x40) r.skip(r.u8_());
    if (flags & 0x20) r.skip(2);
    if (r.u8_() != 0x04 || !descr_len(r, n)) return;
    t.object_type = r.u8_();
    r.skip(1 + 3);
    // The in-box source reports DecoderConfigDescriptor.maxBitrate as
    // MF_MT_AVG_BITRATE: av.mp4's esds holds max 22736 / avg 128000 and the
    // recorded type has "MF_MT_AVG_BITRATE u32=22736".
    t.avg_bitrate = r.be32();
    r.skip(4);
    if (r.fail()) return;
    if (r.u8_() != 0x05 || !descr_len(r, n)) return;
    auto dsi = r.bytes(n);
    if (!r.fail()) t.codec_config.assign(dsi.begin(), dsi.end());
}

void annexb_append(std::vector<u8>& out, std::span<const u8> nal, usize start_code = 4) {
    const u8 sc[4] = {0, 0, 0, 1};
    out.insert(out.end(), sc + (4 - start_code), sc + 4);
    out.insert(out.end(), nal.begin(), nal.end());
}

/// Start-code length of the parameter sets in a sequence header: H.264
/// 3 bytes, HEVC 4 (av.mp4 "MF_MT_MPEG_SEQUENCE_HEADER ... blob len=21" for
/// an 11-byte SPS and a 4-byte PPS; hevc.mp4 len=72 for VPS/SPS/PPS of 60).
usize sequence_start_code(u32 entry_code) {
    return entry_code == fourcc("hvc1") || entry_code == fourcc("hev1") ? 4 : 3;
}

bool parse_avcc(std::span<const u8> b, TrackInfo& t) {
    t.codec_config.assign(b.begin(), b.end());  // the whole record (profile / level at bytes 1 / 3)
    ByteReader r(b);
    r.skip(4);
    t.nalu_length_size = (r.u8_() & 3u) + 1;
    const u32 nsps = r.u8_() & 0x1Fu;
    for (u32 i = 0; i < nsps; ++i) {
        auto s = r.bytes(r.be16());
        if (r.fail()) return false;
        t.parameter_sets.emplace_back(s.begin(), s.end());
    }
    const u32 npps = r.u8_();
    for (u32 i = 0; i < npps; ++i) {
        auto s = r.bytes(r.be16());
        if (r.fail()) return false;
        t.parameter_sets.emplace_back(s.begin(), s.end());
    }
    return !r.fail();
}

bool parse_hvcc(std::span<const u8> b, TrackInfo& t) {
    t.codec_config.assign(b.begin(), b.end());  // the whole record (profile byte 1, level byte 12)
    ByteReader r(b);
    r.skip(21);
    t.nalu_length_size = (r.u8_() & 3u) + 1;
    const u32 arrays = r.u8_();
    std::vector<std::vector<u8>> by_type[3];
    for (u32 i = 0; i < arrays; ++i) {
        const u32 type = r.u8_() & 0x3Fu;
        const u32 n = r.be16();
        for (u32 k = 0; k < n; ++k) {
            auto s = r.bytes(r.be16());
            if (r.fail()) return false;
            if (type >= 32 && type <= 34) by_type[type - 32].emplace_back(s.begin(), s.end());
        }
    }
    for (auto& v : by_type)
        for (auto& p : v) t.parameter_sets.push_back(std::move(p));
    return !r.fail();
}

/// Fills @p t from the first sample entry.
void parse_entry(const std::vector<u8>& entry, u32 handler, TrackInfo& t) {
    ByteReader h(entry);
    h.skip(4);
    t.entry_code = h.be32();
    std::span<const u8> body(entry.data() + 8, entry.size() - 8);
    ByteReader r(body);
    if (handler == fourcc("vide")) {
        r.skip(24);
        t.width = r.be16();
        t.height = r.be16();
        if (r.fail() || body.size() < 78) return;
        bool bad = false;
        for (const auto& c : children(body.subspan(78), bad)) {
            if (c.type == fourcc("avcC")) parse_avcc(c.body, t);
            else if (c.type == fourcc("hvcC")) parse_hvcc(c.body, t);
            else if (c.type == fourcc("pasp") && c.body.size() >= 8) {
                ByteReader p(c.body);
                t.par_num = p.be32();
                t.par_den = p.be32();
                if (!t.par_num || !t.par_den) t.par_num = t.par_den = 1;
            }
        }
        t.parameter_sets_in_band = t.entry_code == fourcc("avc3") || t.entry_code == fourcc("hev1");
        for (const auto& ps : t.parameter_sets) annexb_append(t.sequence_header, ps, sequence_start_code(t.entry_code));
        return;
    }
    // AudioSampleEntry / QuickTime sound description.
    r.skip(8);
    const u16 version = r.be16();
    r.skip(6);
    t.channels = r.be16();
    t.bits_per_sample = r.be16();
    r.skip(4);
    t.sample_rate = r.be32() >> 16;
    usize kids = 28;
    if (version == 1) kids += 16;
    if (version == 2) {
        // sizeOfStructOnly, audioSampleRate (f64), numAudioChannels, 0x7F000000,
        // constBitsPerChannel, formatSpecificFlags, constBytesPerAudioPacket,
        // constLPCMFramesPerAudioPacket.
        ByteReader v2(body.subspan(std::min<usize>(28, body.size())));
        v2.skip(4);
        const u64 bits = v2.be64();
        double rate;
        std::memcpy(&rate, &bits, 8);
        t.channels = v2.be32();
        v2.skip(4);
        t.bits_per_sample = v2.be32();
        if (!v2.fail()) t.sample_rate = static_cast<u32>(rate);
        kids += 36;
    }
    if (r.fail() || body.size() < kids) return;
    bool bad = false;
    for (const auto& c : children(body.subspan(kids), bad)) {
        if (c.type == fourcc("esds")) parse_esds(c.body, t);
        else if (c.type == fourcc("wave")) {
            bool b2 = false;
            for (const auto& w : children(c.body, b2))
                if (w.type == fourcc("esds")) parse_esds(w.body, t);
        }
    }
    switch (t.entry_code) {
        case fourcc("twos"): t.big_endian_pcm = t.bits_per_sample > 8; break;
        case fourcc("raw "): t.unsigned_pcm = true; break;
        case fourcc("ulaw"): t.format_tag = 7; break;  // WAVE_FORMAT_MULAW (mmreg.h)
        case fourcc("alaw"): t.format_tag = 6; break;  // WAVE_FORMAT_ALAW
        case fourcc("fl32"): case fourcc("fl64"): t.float_pcm = true; break;
        default: break;
    }
    if (is_pcm_entry(t.entry_code)) {
        const u32 bytes = std::max<u32>(1, t.bits_per_sample / 8);
        t.block_align = bytes * std::max<u32>(1, t.channels);
        t.avg_bytes_per_sec = t.block_align * t.sample_rate;
        if (t.format_tag == 0) t.format_tag = t.float_pcm ? 3 : 1;
    }
}

// ------------------------------------------------------------------ stbl

DemuxStatus parse_stbl(std::span<const u8> stbl, Trak& t, u64 file_len) {
    bool bad = false;
    const auto kids = children(stbl, bad);
    if (bad) return DemuxStatus::InvalidFormat;
    if (const MemBox* stsd = child(kids, fourcc("stsd"))) {
        ByteReader r(stsd->body);
        r.skip(4);
        const u32 n = r.be32();
        usize at = 8;
        for (u32 i = 0; i < n && at + 8 <= stsd->body.size(); ++i) {
            ByteReader e(stsd->body.subspan(at));
            const u32 size = e.be32();
            if (size < 8 || size > stsd->body.size() - at) return DemuxStatus::InvalidFormat;
            t.entries.emplace_back(stsd->body.begin() + static_cast<long>(at),
                                   stsd->body.begin() + static_cast<long>(at + size));
            at += size;
        }
        // The whole stsd box (MF_MT_MPEG4_SAMPLE_DESCRIPTION).
        const u32 total = static_cast<u32>(stsd->body.size() + 8);
        t.info.sample_description = {static_cast<u8>(total >> 24), static_cast<u8>(total >> 16),
                                     static_cast<u8>(total >> 8), static_cast<u8>(total), 's', 't', 's', 'd'};
        t.info.sample_description.insert(t.info.sample_description.end(), stsd->body.begin(), stsd->body.end());
    }
    if (t.entries.empty()) return DemuxStatus::InvalidFormat;
    // sizes
    std::vector<u32> sizes;
    if (const MemBox* stsz = child(kids, fourcc("stsz"))) {
        ByteReader r(stsz->body);
        r.skip(4);
        const u32 constant = r.be32();
        const u32 count = r.be32();
        if (r.fail()) return DemuxStatus::InvalidFormat;
        if (constant == 0 && static_cast<u64>(count) * 4 > r.left()) return DemuxStatus::InvalidFormat;
        if (count > kMaxSamplesPerTrack) return DemuxStatus::InvalidFormat;
        // A constant size lists no bytes per sample: the samples must fit in
        // the file. Samples past its end can never be delivered (a cut file
        // ends at the last whole sample), so the table stops there.
        u32 kept = count;
        if (constant != 0 && static_cast<u64>(count) * constant > file_len)
            kept = static_cast<u32>(file_len / constant);
        sizes.resize(kept, constant);
        if (!constant)
            for (u32 i = 0; i < count; ++i) sizes[i] = r.be32();
    } else if (child(kids, fourcc("stz2")) && !kAcceptStz2) {
        return DemuxStatus::Unsupported;
    } else if (const MemBox* stz2 = child(kids, fourcc("stz2"))) {
        ByteReader r(stz2->body);
        r.skip(4 + 3);
        const u32 field = r.u8_();
        const u32 count = r.be32();
        if (r.fail() || (field != 4 && field != 8 && field != 16)) return DemuxStatus::InvalidFormat;
        if (count > kMaxSamplesPerTrack) return DemuxStatus::InvalidFormat;
        if ((static_cast<u64>(count) * field + 7) / 8 > r.left()) return DemuxStatus::InvalidFormat;
        sizes.resize(count);
        for (u32 i = 0; i < count; ++i) {
            if (field == 16) sizes[i] = r.be16();
            else if (field == 8) sizes[i] = r.u8_();
            else {
                const u8 b = r.rest()[0];
                sizes[i] = (i & 1) ? (b & 0x0F) : (b >> 4);
                if (i & 1) r.skip(1);
            }
        }
    } else {
        return DemuxStatus::InvalidFormat;
    }
    const usize n = sizes.size();
    // chunk offsets
    std::vector<u64> chunks;
    if (const MemBox* stco = child(kids, fourcc("stco"))) {
        ByteReader r(stco->body);
        r.skip(4);
        const u32 count = r.be32();
        if (r.fail() || static_cast<u64>(count) * 4 > r.left()) return DemuxStatus::InvalidFormat;
        chunks.resize(count);
        for (auto& c : chunks) c = r.be32();
    } else if (const MemBox* co64 = child(kids, fourcc("co64"))) {
        ByteReader r(co64->body);
        r.skip(4);
        const u32 count = r.be32();
        if (r.fail() || static_cast<u64>(count) * 8 > r.left()) return DemuxStatus::InvalidFormat;
        chunks.resize(count);
        for (auto& c : chunks) c = r.be64();
    } else if (n) {
        return DemuxStatus::InvalidFormat;
    }
    // stsc
    struct Run { u32 first, per, entry; };
    std::vector<Run> runs;
    if (const MemBox* stsc = child(kids, fourcc("stsc"))) {
        ByteReader r(stsc->body);
        r.skip(4);
        const u32 count = r.be32();
        if (r.fail() || static_cast<u64>(count) * 12 > r.left()) return DemuxStatus::InvalidFormat;
        for (u32 i = 0; i < count; ++i) {
            Run x{r.be32(), r.be32(), r.be32()};
            if (x.first == 0 || (!runs.empty() && x.first <= runs.back().first)) return DemuxStatus::InvalidFormat;
            runs.push_back(x);
        }
    } else if (n) {
        return DemuxStatus::InvalidFormat;
    }
    t.samples.resize(n);
    {
        usize s = 0;
        for (usize ri = 0; ri < runs.size() && s < n; ++ri) {
            const u32 last = ri + 1 < runs.size() ? runs[ri + 1].first - 1 : static_cast<u32>(chunks.size());
            for (u32 c = runs[ri].first; c <= last && c <= chunks.size() && s < n; ++c) {
                u64 off = chunks[c - 1];
                for (u32 k = 0; k < runs[ri].per && s < n; ++k, ++s) {
                    t.samples[s].offset = off;
                    t.samples[s].size = sizes[s];
                    t.samples[s].entry = runs[ri].entry ? runs[ri].entry - 1 : 0;
                    t.samples[s].chunk = c - 1;
                    off += sizes[s];
                }
            }
        }
        if (s < n) return DemuxStatus::InvalidFormat;  // fewer chunk slots than samples
    }
    // stts
    if (const MemBox* stts = child(kids, fourcc("stts"))) {
        ByteReader r(stts->body);
        r.skip(4);
        const u32 count = r.be32();
        if (r.fail() || static_cast<u64>(count) * 8 > r.left()) return DemuxStatus::InvalidFormat;
        usize s = 0;
        i64 dts = 0;
        for (u32 i = 0; i < count && s < n; ++i) {
            const u32 k = r.be32(), d = r.be32();
            for (u32 j = 0; j < k && s < n; ++j, ++s) {
                t.samples[s].dts = dts;
                t.samples[s].duration = d;
                dts += d;
            }
        }
        for (; s < n; ++s) t.samples[s].dts = dts;
    }
    if (const MemBox* ctts = child(kids, fourcc("ctts"))) {
        ByteReader r(ctts->body);
        const u8 version = r.u8_();
        r.skip(3);
        const u32 count = r.be32();
        if (r.fail() || static_cast<u64>(count) * 8 > r.left()) return DemuxStatus::InvalidFormat;
        usize s = 0;
        for (u32 i = 0; i < count && s < n; ++i) {
            const u32 k = r.be32(), raw = r.be32();
            const i64 off = version == 1 ? static_cast<i64>(static_cast<i32>(raw)) : static_cast<i64>(raw);
            for (u32 j = 0; j < k && s < n; ++j, ++s) t.samples[s].cts = off;
        }
        t.has_ctts = true;
    }
    if (const MemBox* stss = child(kids, fourcc("stss"))) {
        ByteReader r(stss->body);
        r.skip(4);
        const u32 count = r.be32();
        if (r.fail() || static_cast<u64>(count) * 4 > r.left()) return DemuxStatus::InvalidFormat;
        for (auto& s : t.samples) s.sync = false;
        for (u32 i = 0; i < count; ++i) {
            const u32 k = r.be32();
            if (k >= 1 && k <= n) t.samples[k - 1].sync = true;
        }
    }
    return DemuxStatus::Ok;
}

// ------------------------------------------------------------------ movie

struct Movie {
    u32 timescale{0};
    u64 duration{0};
    u64 fragment_duration{0};  // mehd
    std::array<i32, 9> matrix{};
    bool fragmented{false};
    u64 file_len{~0ull};  // the source's length; ~0 when unknown
    std::vector<Trak> tracks;
};

std::array<i32, 9> read_matrix(ByteReader& r) {
    std::array<i32, 9> m{};
    for (auto& v : m) v = static_cast<i32>(r.be32());
    return m;
}

DemuxStatus parse_trak(std::span<const u8> body, Movie& mv) {
    bool bad = false;
    const auto kids = children(body, bad);
    if (bad) return DemuxStatus::InvalidFormat;
    Trak t;
    std::array<i32, 9> matrix{};
    if (const MemBox* tkhd = child(kids, fourcc("tkhd"))) {
        ByteReader r(tkhd->body);
        const u8 v = r.u8_();
        r.skip(3);
        r.skip(v == 1 ? 16 : 8);
        t.info.id = r.be32();
        r.skip(4);
        t.tkhd_duration = v == 1 ? r.be64() : r.be32();  // movie timescale
        r.skip(8 + 2 + 2 + 2 + 2);
        matrix = read_matrix(r);
        if (r.fail()) return DemuxStatus::InvalidFormat;
    } else {
        return DemuxStatus::InvalidFormat;
    }
    if (const MemBox* edts = child(kids, fourcc("edts"))) {
        bool b2 = false;
        const auto ek = children(edts->body, b2);
        if (const MemBox* elst = child(ek, fourcc("elst"))) {
            ByteReader r(elst->body);
            const u8 v = r.u8_();
            r.skip(3);
            const u32 count = r.be32();
            if (r.fail() || static_cast<u64>(count) * (v == 1 ? 20 : 12) > r.left()) return DemuxStatus::InvalidFormat;
            for (u32 i = 0; i < count; ++i) {
                Edit e;
                if (v == 1) {
                    e.segment_duration = static_cast<i64>(r.be64());
                    e.media_time = static_cast<i64>(r.be64());
                } else {
                    e.segment_duration = r.be32();
                    e.media_time = static_cast<i32>(r.be32());
                }
                e.rate = static_cast<i32>(r.be32());
                t.edits.push_back(e);
            }
        }
    }
    const MemBox* mdia = child(kids, fourcc("mdia"));
    if (!mdia) return DemuxStatus::InvalidFormat;
    const auto mk = children(mdia->body, bad);
    if (bad) return DemuxStatus::InvalidFormat;
    u64 media_duration = 0;
    if (const MemBox* mdhd = child(mk, fourcc("mdhd"))) {
        ByteReader r(mdhd->body);
        const u8 v = r.u8_();
        r.skip(3);
        r.skip(v == 1 ? 16 : 8);
        t.info.timescale = r.be32();
        media_duration = v == 1 ? r.be64() : r.be32();
        const u16 lang = r.be16();
        if (r.fail() || !t.info.timescale) return DemuxStatus::InvalidFormat;
        std::string l(3, ' ');
        for (int i = 0; i < 3; ++i) l[static_cast<usize>(i)] = static_cast<char>(((lang >> (10 - 5 * i)) & 0x1F) + 0x60);
        if (l != "und" && lang != 0) t.info.language = l;
    } else {
        return DemuxStatus::InvalidFormat;
    }
    if (const MemBox* hdlr = child(mk, fourcc("hdlr"))) {
        ByteReader r(hdlr->body);
        r.skip(8);
        t.handler = r.be32();
    }
    if (t.handler != fourcc("vide") && t.handler != fourcc("soun")) return DemuxStatus::Ok;  // other tracks ignored
    t.info.kind = t.handler == fourcc("vide") ? TrackKind::Video : TrackKind::Audio;
    const MemBox* minf = child(mk, fourcc("minf"));
    if (!minf) return DemuxStatus::InvalidFormat;
    const auto nk = children(minf->body, bad);
    const MemBox* stbl = child(nk, fourcc("stbl"));
    if (bad || !stbl) return DemuxStatus::InvalidFormat;
    if (auto st = parse_stbl(stbl->body, t, mv.file_len); st != DemuxStatus::Ok) return st;
    // The type's frame size and parameter sets come from the LAST sample
    // entry (multi_stsd.mp4 "MF_MT_FRAME_SIZE u64=320,240"); the header a
    // sync sample is prefixed with is the first entry's (read()).
    parse_entry(t.entries.back(), t.handler, t.info);
    t.info.current_entry = t.samples.empty() ? 0 : t.samples[0].entry;
    t.info.rotation_degrees = (rotation_of(matrix) + rotation_of(mv.matrix)) % 360;
    t.info.duration_hns = ticks_to_hns(static_cast<i64>(media_duration), t.info.timescale);
    t.pcm = t.info.kind == TrackKind::Audio && is_pcm_entry(t.info.entry_code);
    mv.tracks.push_back(std::move(t));
    return DemuxStatus::Ok;
}

/// iTunes gapless playback information: moov/udta/meta/ilst/'----' with
/// mean "com.apple.iTunes" and name "iTunSMPB", whose data text is
/// " 00000000 <delay> <padding> <sample count> ..." in hexadecimal. The
/// in-box MPEG-4 source exposes the delay and padding as
/// MF_SD_AUDIO_ENCODER_DELAY / _PADDING when the tag is present
/// (mf_m5_source_probe "== Source a.m4a": "sd 0 MF_SD_AUDIO_ENCODER_PADDING
/// ... u32=0" over a tag holding 00000000 00000000; av.mp4, whose moov has
/// no udta, has neither).
void parse_gapless(std::span<const u8> udta, Movie& mv) {
    bool bad = false;
    for (const auto& meta : children(udta, bad)) {
        if (meta.type != fourcc("meta") || meta.body.size() < 4) continue;
        bool b2 = false;
        for (const auto& ilst : children(meta.body.subspan(4), b2)) {
            if (ilst.type != fourcc("ilst")) continue;
            bool b3 = false;
            for (const auto& item : children(ilst.body, b3)) {
                if (item.type != fourcc("----")) continue;
                bool b4 = false;
                std::string name, text;
                for (const auto& f : children(item.body, b4)) {
                    if (f.type == fourcc("name") && f.body.size() >= 4)
                        name.assign(f.body.begin() + 4, f.body.end());
                    else if (f.type == fourcc("data") && f.body.size() >= 8)
                        text.assign(f.body.begin() + 8, f.body.end());
                }
                if (name != "iTunSMPB") continue;
                u32 fields[3] = {0, 0, 0};
                usize n = 0, at = 0;
                while (n < 3 && at < text.size()) {
                    while (at < text.size() && text[at] == ' ') ++at;
                    usize end = at;
                    u64 v = 0;
                    while (end < text.size() && std::isxdigit(static_cast<unsigned char>(text[end])) && end - at < 16) {
                        const char ch = text[end];
                        v = v * 16 + static_cast<u64>(ch <= '9' ? ch - '0' : (ch | 0x20) - 'a' + 10);
                        ++end;
                    }
                    if (end == at) break;
                    fields[n++] = static_cast<u32>(v);
                    at = end;
                }
                if (n < 3) continue;
                for (auto& t : mv.tracks) {
                    if (t.info.kind != TrackKind::Audio) continue;
                    t.info.has_gapless_info = true;
                    t.info.encoder_delay = fields[1];
                    t.info.encoder_padding = fields[2];
                }
            }
        }
    }
}

DemuxStatus parse_moov(std::span<const u8> moov, Movie& mv) {
    bool bad = false;
    const auto kids = children(moov, bad);
    if (bad) return DemuxStatus::InvalidFormat;
    const MemBox* mvhd = child(kids, fourcc("mvhd"));
    if (!mvhd) return DemuxStatus::InvalidFormat;
    {
        ByteReader r(mvhd->body);
        const u8 v = r.u8_();
        r.skip(3);
        r.skip(v == 1 ? 16 : 8);
        mv.timescale = r.be32();
        mv.duration = v == 1 ? r.be64() : r.be32();
        r.skip(4 + 2 + 10);
        mv.matrix = read_matrix(r);
        if (r.fail() || !mv.timescale) return DemuxStatus::InvalidFormat;
    }
    if (const MemBox* mvex = child(kids, fourcc("mvex"))) {
        mv.fragmented = true;
        bool b2 = false;
        for (const auto& c : children(mvex->body, b2)) {
            if (c.type == fourcc("mehd")) {
                ByteReader r(c.body);
                const u8 v = r.u8_();
                r.skip(3);
                mv.fragment_duration = v == 1 ? r.be64() : r.be32();
            }
        }
    }
    for (const auto& c : kids)
        if (c.type == fourcc("trak"))
            if (auto st = parse_trak(c.body, mv); st != DemuxStatus::Ok) return st;
    if (const MemBox* udta = child(kids, fourcc("udta"))) parse_gapless(udta->body, mv);
    if (mv.fragmented) {
        bool b2 = false;
        const MemBox* mvex = child(kids, fourcc("mvex"));
        for (const auto& c : children(mvex->body, b2)) {
            if (c.type != fourcc("trex")) continue;
            ByteReader r(c.body);
            r.skip(4);
            const u32 id = r.be32();
            for (auto& t : mv.tracks) {
                if (t.info.id != id) continue;
                t.trex_entry = r.be32();
                t.trex_duration = r.be32();
                t.trex_size = r.be32();
                t.trex_flags = r.be32();
            }
        }
    }
    return DemuxStatus::Ok;
}

// 14496-12 8.8.7 / 8.8.8, base data offset rules of 8.8.7.1.
DemuxStatus parse_moof(std::span<const u8> moof, u64 moof_offset, Movie& mv) {
    bool bad = false;
    const auto kids = children(moof, bad);
    if (bad) return DemuxStatus::InvalidFormat;
    u64 previous_end = moof_offset;  // first traf: the moof itself
    for (const auto& traf : kids) {
        if (traf.type != fourcc("traf")) continue;
        const auto tk = children(traf.body, bad);
        if (bad) return DemuxStatus::InvalidFormat;
        const MemBox* tfhd = child(tk, fourcc("tfhd"));
        if (!tfhd) return DemuxStatus::InvalidFormat;
        ByteReader h(tfhd->body);
        h.skip(1);
        const u32 flags = h.be24();
        const u32 id = h.be32();
        Trak* t = nullptr;
        for (auto& x : mv.tracks)
            if (x.info.id == id) t = &x;
        u64 base = (flags & 0x020000) ? moof_offset : previous_end;
        if (flags & 0x000001) base = h.be64();
        u32 entry = 0, dur = 0, size = 0, sflags = 0;
        if (t) entry = t->trex_entry, dur = t->trex_duration, size = t->trex_size, sflags = t->trex_flags;
        if (flags & 0x000002) entry = h.be32();
        if (flags & 0x000008) dur = h.be32();
        if (flags & 0x000010) size = h.be32();
        if (flags & 0x000020) sflags = h.be32();
        if (h.fail()) return DemuxStatus::InvalidFormat;
        if (!t) continue;  // a track the movie ignores
        if (const MemBox* tfdt = child(tk, fourcc("tfdt"))) {
            ByteReader r(tfdt->body);
            const u8 v = r.u8_();
            r.skip(3);
            const u64 base_dts = v == 1 ? r.be64() : r.be32();
            if (r.fail()) return DemuxStatus::InvalidFormat;  // a body shorter than its version's field
            t->next_fragment_dts = static_cast<i64>(base_dts);
        }
        u64 data_end = base;
        for (const auto& run : tk) {
            if (run.type != fourcc("trun")) continue;
            ByteReader r(run.body);
            const u8 v = r.u8_();
            const u32 tf = r.be24();
            const u32 count = r.be32();
            u64 offset = data_end;
            if (tf & 0x000001) offset = base + static_cast<u64>(static_cast<i64>(static_cast<i32>(r.be32())));
            u32 first_flags = sflags;
            const bool has_first = tf & 0x000004;
            if (has_first) first_flags = r.be32();
            const usize per = ((tf & 0x100) ? 4 : 0) + ((tf & 0x200) ? 4 : 0) + ((tf & 0x400) ? 4 : 0) + ((tf & 0x800) ? 4 : 0);
            if (r.fail() || static_cast<u64>(count) * per > r.left()) return DemuxStatus::InvalidFormat;
            if (count > kMaxSamplesPerTrack - std::min<u64>(t->samples.size(), kMaxSamplesPerTrack))
                return DemuxStatus::InvalidFormat;
            // Without per-sample sizes every sample has the default size (at
            // least one byte of data each): a run cannot list more samples
            // than the file holds behind its data offset.
            u32 kept = count;
            if (!(tf & 0x200)) {
                const u64 room = offset < mv.file_len ? mv.file_len - offset : 0;
                const u64 fit = room / std::max<u32>(size, 1);
                if (count > fit) kept = static_cast<u32>(fit);
            }
            for (u32 i = 0; i < kept; ++i) {
                Sample s;
                s.duration = (tf & 0x100) ? r.be32() : dur;
                s.size = (tf & 0x200) ? r.be32() : size;
                u32 f = (tf & 0x400) ? r.be32() : sflags;
                if (i == 0 && has_first) f = first_flags;
                if (tf & 0x800) {
                    const u32 raw = r.be32();
                    s.cts = v == 1 ? static_cast<i64>(static_cast<i32>(raw)) : static_cast<i64>(raw);
                    t->has_ctts = t->has_ctts || s.cts != 0;
                }
                s.sync = (f & 0x00010000u) == 0;  // sample_is_non_sync_sample (8.8.3.1)
                s.run_start = i == 0;
                s.offset = offset;
                s.entry = entry ? entry - 1 : 0;
                s.chunk = static_cast<u32>(t->samples.size());
                s.dts = t->next_fragment_dts;
                t->next_fragment_dts += s.duration;
                offset += s.size;
                t->samples.push_back(s);
            }
            data_end = offset;
        }
        previous_end = data_end;
    }
    return DemuxStatus::Ok;
}

// ------------------------------------------------------------------ presentation

/// The movie duration (mvhd / mehd) as the in-box source reports it in
/// MF_PD_DURATION: seconds as a double, then times 10^7, truncated. Every
/// "== Source <file>" row of mf_m5_source_probe agrees; gap.mp4 (2280 at
/// timescale 1000) is the one where it differs from exact integer math:
/// "MF_PD_DURATION u64=0,22799999" (2.28 is 2.2799999999999998 as a double).
i64 movie_duration_hns(u64 ticks, u32 timescale) {
    if (!timescale) return 0;
    const double seconds = static_cast<double>(ticks) / static_cast<double>(timescale);
    return static_cast<i64>(seconds * 1e7);
}

void compute_times(Trak& t, u32 movie_ts, bool fragmented) {
    const usize n = t.samples.size();
    t.pts.assign(n, 0);
    t.dts.assign(n, 0);
    t.dur.assign(n, 0);
    t.presented.assign(n, 1);
    const u32 ts = t.info.timescale;
    // Segments of a multi-entry edit list (a single entry is not applied).
    struct Seg { i64 pres_start; i64 media_time; i64 media_len; };
    std::vector<Seg> segs;
    if (t.edits.size() > 1 && movie_ts) {
        i64 at = 0, first = -1;
        for (const auto& e : t.edits) {
            if (e.media_time >= 0) {
                if (first < 0) first = at;
                segs.push_back({at, e.media_time, e.segment_duration * ts / movie_ts});
            }
            at += e.segment_duration;
        }
        for (auto& s : segs) s.pres_start -= first;
    }
    for (usize i = 0; i < n; ++i) {
        const Sample& s = t.samples[i];
        const i64 base_pts = ticks_to_hns(s.dts, ts) + ticks_to_hns(s.cts, ts);
        const i64 base_dts = ticks_to_hns(s.dts, ts);
        if (segs.empty()) {
            t.pts[i] = base_pts;
            t.dts[i] = base_dts;
            continue;
        }
        const i64 c = s.dts + s.cts;
        const Seg* hit = nullptr;
        for (const auto& g : segs)
            if (c >= g.media_time && c < g.media_time + g.media_len) {
                hit = &g;
                break;
            }
        if (!hit) {
            t.presented[i] = 0;
            continue;
        }
        const i64 shift = ticks_to_hns(hit->pres_start, movie_ts) - ticks_to_hns(hit->media_time, ts);
        t.pts[i] = base_pts + shift;
        t.dts[i] = std::max<i64>(0, base_dts + shift);
    }
    // Durations.
    for (usize i = 0; i < n; ++i) t.dur[i] = ticks_to_hns(t.samples[i].duration, ts);
    if (t.has_ctts && t.info.kind == TrackKind::Video && !fragmented) {
        std::vector<usize> order;
        for (usize i = 0; i < n; ++i)
            if (t.presented[i]) order.push_back(i);
        std::stable_sort(order.begin(), order.end(), [&](usize a, usize b) { return t.pts[a] < t.pts[b]; });
        for (usize k = 0; k + 1 < order.size(); ++k) t.dur[order[k]] = t.pts[order[k + 1]] - t.pts[order[k]];
    }
}

/// Merges the samples of each chunk of an uncompressed audio track.
void merge_pcm_chunks(Trak& t) {
    std::vector<Sample> out;
    for (const auto& s : t.samples) {
        if (!out.empty() && out.back().chunk == s.chunk && out.back().entry == s.entry &&
            out.back().offset + out.back().size == s.offset) {
            out.back().size += s.size;
            out.back().duration += s.duration;
            continue;
        }
        out.push_back(s);
    }
    t.samples = std::move(out);
}

// ------------------------------------------------------------------ demuxer

class IsoBmffDemuxer final : public IDemuxer {
public:
    IsoBmffDemuxer(IByteSource& src, Movie mv, u32 brand) : m_src(src), m_movie(std::move(mv)) {
        m_info.kind = ContainerKind::IsoBmff;
        m_info.major_brand = brand;
        m_info.fragmented = m_movie.fragmented;
        for (auto& t : m_movie.tracks) {
            if (t.pcm) merge_pcm_chunks(t);
            compute_times(t, m_movie.timescale, m_movie.fragmented);
            t.info.sample_count = static_cast<u32>(t.samples.size());
            // Frame rate from the most common sample duration.
            if (t.info.kind == TrackKind::Video && !t.samples.empty()) {
                std::vector<u32> d;
                for (const auto& s : t.samples) d.push_back(s.duration);
                std::sort(d.begin(), d.end());
                u32 best = d[0], best_n = 0, run = 0;
                for (usize i = 0; i < d.size(); ++i) {
                    run = (i && d[i] == d[i - 1]) ? run + 1 : 1;
                    if (run > best_n) best_n = run, best = d[i];
                }
                if (best) {
                    const u32 g = std::gcd(t.info.timescale, best);
                    t.info.fps_num = t.info.timescale / g;
                    t.info.fps_den = best / g;
                }
            }
            m_info.tracks.push_back(t.info);
        }
        // MF_MT_AVG_BITRATE as the in-box source reports it: the track's
        // sample bytes over the presentation duration (av.mp4 H.264
        // "u32=226270" over 0.8 s of 1.28; elst.mp4 "u32=139243" over its
        // 1.3 s edited duration), unless an esds declares one.
        if (m_movie.duration) m_info.duration_hns = movie_duration_hns(m_movie.duration, m_movie.timescale);
        else if (m_movie.fragment_duration)
            m_info.duration_hns = movie_duration_hns(m_movie.fragment_duration, m_movie.timescale);
        else
            for (const auto& t : m_movie.tracks)
                for (usize i = 0; i < t.samples.size(); ++i)
                    m_info.duration_hns = std::max(m_info.duration_hns, t.pts[i] + t.dur[i]);
        if (m_info.duration_hns > 0) {
            for (usize k = 0; k < m_movie.tracks.size(); ++k) {
                // An esds avgBitrate is kept (hevc.mp4 AAC "u32=128000", av.mp4
                // "u32=22736" as AVAssetWriter declared them).
                if (m_movie.tracks[k].info.kind == TrackKind::Audio && m_movie.tracks[k].info.avg_bitrate) continue;
                u64 bytes = 0;
                for (const auto& smp : m_movie.tracks[k].samples) bytes += smp.size;
                // Over the track's tkhd duration (co64.mp4 video "u32=226270"
                // over tkhd 800 / 1000 in a 1.28 s movie), else the movie's.
                const Trak& tk = m_movie.tracks[k];
                const i64 dur = tk.tkhd_duration ? movie_duration_hns(tk.tkhd_duration, m_movie.timescale)
                                                 : m_info.duration_hns;
                if (dur <= 0) continue;
                const u64 rate = static_cast<u64>(static_cast<__int128>(bytes) * 8 * 10'000'000 / dur);
                m_movie.tracks[k].info.avg_bitrate = rate;
                m_info.tracks[k].avg_bitrate = rate;
            }
        }
    }

    const ContainerInfo& info() const override { return m_info; }

    DemuxStatus read(u32 track, Packet& out) override {
        if (track >= m_movie.tracks.size()) return DemuxStatus::OutOfRange;
        Trak& t = m_movie.tracks[track];
        while (t.next < t.samples.size() && !t.presented[t.next]) ++t.next;
        if (t.next >= t.samples.size()) return DemuxStatus::EndOfData;
        const usize i = t.next;
        const Sample& s = t.samples[i];
        std::vector<u8> raw(s.size);
        usize got = 0;
        if (s.size) {
            const DemuxStatus st = m_src.read_at(s.offset, raw, got);
            if (st != DemuxStatus::Ok && st != DemuxStatus::EndOfData) return st;
            if (got < s.size) {
                t.next = t.samples.size();  // the data ends inside this sample
                return DemuxStatus::EndOfData;
            }
        }
        out = Packet{};
        out.track = track;
        out.pts_hns = t.pts[i];
        out.dts_hns = t.dts[i];
        out.has_dts = t.dts[i] != t.pts[i];
        out.duration_hns = t.dur[i];
        out.file_offset = s.offset;
        out.key = s.sync;
        out.entry_index = s.entry;
        out.discontinuity = t.discontinuity;
        t.discontinuity = false;
        const u32 code = s.entry < t.entries.size() && t.entries[s.entry].size() >= 8
                             ? (u32{t.entries[s.entry][4]} << 24) | (u32{t.entries[s.entry][5]} << 16) |
                                   (u32{t.entries[s.entry][6]} << 8) | t.entries[s.entry][7]
                             : t.info.entry_code;
        if (t.info.kind == TrackKind::Video && is_nal_entry(code) && t.info.nalu_length_size) {
            // The first entry's parameter sets, whichever entry the sample
            // uses (multi_stsd.mp4 "#24 ... len=9925": a 21-byte header of
            // entry 1 before a sample of entry 2, whose own header is 20).
            const auto& sequence = sequence_header_of(t, 0);
            if (s.sync && !t.info.parameter_sets_in_band) {
                out.data = sequence.first;
                out.nalu_lengths = sequence.second;
                out.prepended_nalus = static_cast<u32>(sequence.second.size());
            }
            ByteReader r(raw);
            const u32 ls = t.info.nalu_length_size;
            while (r.left() >= ls) {
                u32 len = 0;
                for (u32 k = 0; k < ls; ++k) len = (len << 8) | r.u8_();
                auto nal = r.bytes(len);
                if (r.fail()) return DemuxStatus::InvalidFormat;
                annexb_append(out.data, nal);
                out.nalu_lengths.push_back(len + 4);
            }
        } else if (t.info.big_endian_pcm && t.info.bits_per_sample == 16) {
            for (usize k = 0; k + 1 < raw.size(); k += 2) std::swap(raw[k], raw[k + 1]);
            out.data = std::move(raw);
        } else {
            out.data = std::move(raw);
        }
        ++t.next;
        return DemuxStatus::Ok;
    }

    DemuxStatus seek(i64 hns) override {
        if (hns < 0) return DemuxStatus::OutOfRange;
        if (m_info.duration_hns && hns > m_info.duration_hns) return DemuxStatus::OutOfRange;
        for (auto& t : m_movie.tracks) {
            // A fragmented movie is entered at the start of the track run
            // holding the time (frag.mp4 "after seek 0.5 s first sample
            // stream 0: time=4053125": the second fragment's first audio
            // sample, not the frame at 0.5 s); others at the last sync sample.
            usize best = SIZE_MAX;
            for (usize i = 0; i < t.samples.size(); ++i) {
                const bool entry = m_movie.fragmented ? t.samples[i].run_start && t.samples[i].sync : t.samples[i].sync;
                if (t.presented[i] && entry && t.pts[i] <= hns) best = i;
            }
            if (best == SIZE_MAX) {
                best = 0;
                while (best < t.samples.size() && !t.presented[best]) ++best;
            }
            // At or after the end of the track's last presented sample
            // (exactly the duration) the track delivers nothing, as the
            // framed audio sources do ("-- pcm16.wav seek 0.5 s ... MEEndOfStream").
            i64 track_end = 0;
            for (usize i = 0; i < t.samples.size(); ++i)
                if (t.presented[i]) track_end = std::max(track_end, t.pts[i] + t.dur[i]);
            if (hns >= track_end) best = t.samples.size();
            t.next = best;
            t.discontinuity = true;
        }
        return DemuxStatus::Ok;
    }

    DemuxStatus nearest_key_frames(i64 hns, i64& previous, i64& next) override {
        const Trak* t = nullptr;
        for (const auto& x : m_movie.tracks)
            if (x.info.kind == TrackKind::Video) { t = &x; break; }
        if (!t && !m_movie.tracks.empty()) t = &m_movie.tracks[0];
        if (!t) return DemuxStatus::Unsupported;
        bool have_prev = false, have_next = false;
        previous = next = 0;
        for (usize i = 0; i < t->samples.size(); ++i) {
            if (!t->presented[i] || !t->samples[i].sync) continue;
            const i64 p = t->pts[i];
            if (p <= hns && (!have_prev || p > previous)) previous = p, have_prev = true;
            if (p > hns && (!have_next || p < next)) next = p, have_next = true;
        }
        if (!have_prev) return DemuxStatus::OutOfRange;
        if (!have_next) next = previous;
        return DemuxStatus::Ok;
    }

private:
    const std::pair<std::vector<u8>, std::vector<u32>>& sequence_header_of(Trak& t, u32 entry) {
        auto it = m_seq.find({&t, entry});
        if (it != m_seq.end()) return it->second;
        TrackInfo ti;
        if (entry < t.entries.size()) parse_entry(t.entries[entry], t.handler, ti);
        std::pair<std::vector<u8>, std::vector<u32>> v;
        const usize sc = sequence_start_code(ti.entry_code);
        for (const auto& ps : ti.parameter_sets) {
            annexb_append(v.first, ps, sc);
            v.second.push_back(static_cast<u32>(ps.size() + sc));
        }
        return m_seq.emplace(std::make_pair(&t, entry), std::move(v)).first->second;
    }

    IByteSource& m_src;
    Movie m_movie;
    ContainerInfo m_info;
    std::map<std::pair<const Trak*, u32>, std::pair<std::vector<u8>, std::vector<u32>>> m_seq;
};

DemuxStatus load_box(IByteSource& src, const Box& b, std::vector<u8>& out) {
    if (b.size - b.header > kMaxBoxInMemory) return DemuxStatus::InvalidFormat;
    out.resize(static_cast<usize>(b.size - b.header));
    usize got = 0;
    const DemuxStatus st = src.read_at(b.body(), out, got);
    if (st != DemuxStatus::Ok && st != DemuxStatus::EndOfData) return st;
    if (got < out.size()) return DemuxStatus::InvalidFormat;  // truncated inside the box
    return DemuxStatus::Ok;
}

}  // namespace

DemuxStatus next_box(IByteSource& src, u64 at, u64 end, Box& out) {
    if (at >= end || end - at < 8) return DemuxStatus::EndOfData;
    // Exactly the header bytes: a forward-only source must still be able to
    // read the body that follows.
    u8 h[16];
    usize got = 0;
    DemuxStatus st = src.read_at(at, std::span<u8>(h, 8), got);
    if (st != DemuxStatus::Ok && st != DemuxStatus::EndOfData) return st;
    if (got < 8) return DemuxStatus::EndOfData;
    ByteReader r(std::span<const u8>(h, 8));
    u64 size = r.be32();
    out.type = r.be32();
    out.offset = at;
    out.header = 8;
    if (size == 1) {
        if (end - at < 16) return DemuxStatus::InvalidFormat;
        st = src.read_at(at + 8, std::span<u8>(h + 8, 8), got);
        if ((st != DemuxStatus::Ok && st != DemuxStatus::EndOfData) || got < 8) return DemuxStatus::InvalidFormat;
        ByteReader x(std::span<const u8>(h + 8, 8));
        size = x.be64();
        out.header = 16;
    } else if (size == 0) {
        size = end - at;
    }
    if (out.type == fourcc("uuid")) out.header += 16;
    if (size < out.header || size > end - at) return DemuxStatus::InvalidFormat;
    out.size = size;
    return DemuxStatus::Ok;
}

DemuxStatus open_isobmff(IByteSource& src, std::unique_ptr<IDemuxer>& out) {
    const auto len = src.length();
    const u64 end = len ? *len : ~0ull;
    Movie mv;
    mv.file_len = end;
    bool have_moov = false;
    bool seen_mdat = false;
    u32 brand = 0;
    u64 at = 0;
    std::vector<std::pair<u64, Box>> moofs;
    for (;;) {
        Box b;
        DemuxStatus st = next_box(src, at, end, b);
        if (st == DemuxStatus::EndOfData) break;
        if (st != DemuxStatus::Ok) {
            // A box that runs past the end of the file: the file is cut.
            if (have_moov) break;
            return st;
        }
        if (b.type == fourcc("ftyp") && at == 0) {
            u8 h[4];
            usize got = 0;
            if (src.read_at(b.body(), h, got) == DemuxStatus::Ok && got == 4)
                brand = (u32{h[0]} << 24) | (u32{h[1]} << 16) | (u32{h[2]} << 8) | h[3];
        } else if (b.type == fourcc("moov") && !have_moov) {
            if (seen_mdat && !src.seekable()) return DemuxStatus::NotSeekable;
            std::vector<u8> body;
            if ((st = load_box(src, b, body)) != DemuxStatus::Ok) return st;
            if ((st = parse_moov(body, mv)) != DemuxStatus::Ok) return st;
            have_moov = true;
            if (!mv.fragmented) break;
        } else if (b.type == fourcc("moof")) {
            moofs.push_back({b.offset, b});
        } else if (b.type == fourcc("mdat")) {
            seen_mdat = true;
            if (!have_moov && !src.seekable()) return DemuxStatus::NotSeekable;
        }
        at = b.end();
    }
    if (!have_moov) return DemuxStatus::InvalidFormat;
    if (mv.tracks.empty()) return DemuxStatus::Unsupported;
    for (const auto& [offset, b] : moofs) {
        std::vector<u8> body;
        if (load_box(src, b, body) != DemuxStatus::Ok) break;
        if (parse_moof(body, offset, mv) != DemuxStatus::Ok) return DemuxStatus::InvalidFormat;
    }
    out = std::make_unique<IsoBmffDemuxer>(src, std::move(mv), brand);
    return DemuxStatus::Ok;
}

}  // namespace vitreo::media::demux
