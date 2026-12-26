// SPDX-License-Identifier: LGPL-2.1-only
//
// In-tree container files (see mf_test_containers.hpp).

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <Foundation/Foundation.h>

#include "mf_test_containers.hpp"
#include "iso_bmff_writer.hpp"
#include "mpeg_audio_frames.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>

namespace vitreo::mediatest {

namespace {

[[noreturn]] void die(const std::string& what) {
    std::fprintf(stderr, "mf_test_containers: %s\n", what.c_str());
    std::abort();
}

void put16le(std::vector<u8>& v, u32 x) { v.push_back(static_cast<u8>(x)); v.push_back(static_cast<u8>(x >> 8)); }
void put32le(std::vector<u8>& v, u32 x) { put16le(v, x & 0xFFFF); put16le(v, x >> 16); }
void put_tag(std::vector<u8>& v, const char* t) { v.insert(v.end(), t, t + 4); }

std::string fcc_str(u32 c) {
    std::string s(4, ' ');
    for (int i = 0; i < 4; ++i) {
        const char ch = static_cast<char>(c >> (24 - 8 * i));
        s[static_cast<usize>(i)] = (ch >= 0x20 && ch < 0x7F) ? ch : '.';
    }
    return s;
}

// ------------------------------------------------------------------ facts (ISO BMFF)

u32 be32(const u8* p) { return (u32{p[0]} << 24) | (u32{p[1]} << 16) | (u32{p[2]} << 8) | p[3]; }
u64 be64(const u8* p) { return (u64{be32(p)} << 32) | be32(p + 4); }

struct BoxRef { u32 type; usize start, body, end; };

std::vector<BoxRef> children(const std::vector<u8>& b, usize from, usize to) {
    std::vector<BoxRef> out;
    usize at = from;
    while (at + 8 <= to) {
        u64 size = be32(&b[at]);
        const u32 type = be32(&b[at + 4]);
        usize hdr = 8;
        if (size == 1) {
            if (at + 16 > to) break;
            size = be64(&b[at + 8]);
            hdr = 16;
        } else if (size == 0) {
            size = to - at;
        }
        if (size < hdr) break;
        const usize end = at + size > to ? to : static_cast<usize>(at + size);  // truncated files
        out.push_back({type, at, at + hdr, end});
        if (at + size > to) break;
        at += static_cast<usize>(size);
    }
    return out;
}

const BoxRef* find(const std::vector<BoxRef>& v, const char (&t)[5]) {
    for (const auto& x : v)
        if (x.type == fourcc(t)) return &x;
    return nullptr;
}

std::string describe_isobmff(const std::vector<u8>& b) {
    std::ostringstream f;
    const auto top = children(b, 0, b.size());
    u64 moov_off = 0, mdat_off = 0;
    u32 frags = 0;
    std::map<u32, u64> tfdt_first;
    for (const auto& x : top) {
        if (x.type == fourcc("moov") && !moov_off) moov_off = x.start;
        if (x.type == fourcc("mdat") && !mdat_off) mdat_off = x.start;
        if (x.type == fourcc("moof")) {
            ++frags;
            for (const auto& traf : children(b, x.body, x.end)) {
                if (traf.type != fourcc("traf")) continue;
                const auto tc = children(b, traf.body, traf.end);
                const BoxRef* tfhd = find(tc, "tfhd");
                const BoxRef* tfdt = find(tc, "tfdt");
                if (!tfhd || !tfdt) continue;
                const u32 id = be32(&b[tfhd->body + 4]);
                const u64 t = b[tfdt->body] == 1 ? be64(&b[tfdt->body + 4]) : be32(&b[tfdt->body + 4]);
                tfdt_first.emplace(id, t);
            }
        }
    }
    if (const BoxRef* moov = find(top, "moov")) {
        for (const auto& trak : children(b, moov->body, moov->end)) {
            if (trak.type != fourcc("trak")) continue;
            const auto tk = children(b, trak.body, trak.end);
            const BoxRef* tkhd = find(tk, "tkhd");
            const BoxRef* mdia = find(tk, "mdia");
            if (!tkhd || !mdia) continue;
            const bool v1 = b[tkhd->body] == 1;
            const u32 id = be32(&b[tkhd->body + (v1 ? 20 : 12)]);
            const auto md = children(b, mdia->body, mdia->end);
            const BoxRef* mdhd = find(md, "mdhd");
            const BoxRef* hdlr = find(md, "hdlr");
            const BoxRef* minf = find(md, "minf");
            u32 ts = 0;
            if (mdhd) ts = be32(&b[mdhd->body + (b[mdhd->body] == 1 ? 20 : 12)]);
            const u32 handler = hdlr ? be32(&b[hdlr->body + 8]) : 0;
            u32 entry = 0, samples = 0;
            i64 first_cts = 0;
            if (minf) {
                const auto mc = children(b, minf->body, minf->end);
                const BoxRef* stbl = find(mc, "stbl");
                if (stbl) {
                    const auto st = children(b, stbl->body, stbl->end);
                    if (const BoxRef* stsd = find(st, "stsd"); stsd && stsd->body + 16 <= stsd->end)
                        entry = be32(&b[stsd->body + 12]);
                    if (const BoxRef* stsz = find(st, "stsz")) samples = be32(&b[stsz->body + 8]);
                    if (const BoxRef* stz2 = find(st, "stz2")) samples = be32(&b[stz2->body + 8]);
                    if (const BoxRef* ctts = find(st, "ctts"); ctts && be32(&b[ctts->body + 4]) > 0)
                        first_cts = static_cast<i32>(be32(&b[ctts->body + 12]));
                }
            }
            std::string elst;
            if (const BoxRef* edts = find(tk, "edts")) {
                const auto ec = children(b, edts->body, edts->end);
                if (const BoxRef* el = find(ec, "elst")) {
                    const bool e1 = b[el->body] == 1;
                    const u32 n = be32(&b[el->body + 4]);
                    usize p = el->body + 8;
                    for (u32 i = 0; i < n && p + (e1 ? 20 : 12) <= el->end; ++i) {
                        const i64 seg = e1 ? static_cast<i64>(be64(&b[p])) : be32(&b[p]);
                        const i64 mt = e1 ? static_cast<i64>(be64(&b[p + 8])) : static_cast<i32>(be32(&b[p + 4]));
                        const i32 rate = static_cast<i32>(be32(&b[p + (e1 ? 16 : 8)]));
                        p += e1 ? 20 : 12;
                        if (!elst.empty()) elst += ';';
                        elst += std::to_string(seg) + "," + std::to_string(mt) + "," + std::to_string(rate);
                    }
                }
            }
            const auto fd = tfdt_first.find(id);
            f << "track id=" << id << " handler=" << fcc_str(handler) << " timescale=" << ts
              << " entry=" << fcc_str(entry) << " samples=" << samples
              << " first_dts=" << (fd == tfdt_first.end() ? 0 : fd->second) << " first_cts_offset=" << first_cts
              << " elst=" << (elst.empty() ? "none" : elst) << '\n';
        }
        const auto mv = children(b, moov->body, moov->end);
        if (const BoxRef* mvhd = find(mv, "mvhd"))
            f << "mvhd_timescale=" << be32(&b[mvhd->body + (b[mvhd->body] == 1 ? 20 : 12)]) << '\n';
    }
    f << "moov_offset=" << moov_off << " mdat_offset=" << mdat_off << " fragments=" << frags << " size=" << b.size()
      << '\n';
    return f.str();
}

// ------------------------------------------------------------------ AVAssetWriter (M0 recipes)

std::vector<u8> read_file(NSString* path) {
    NSData* d = [NSData dataWithContentsOfFile:path];
    if (!d) die(std::string("read ") + path.UTF8String);
    const u8* p = static_cast<const u8*>(d.bytes);
    return {p, p + d.length};
}

CMSampleBufferRef video_sample(const EsStream& es, usize i, CMFormatDescriptionRef fmt, bool hevc) {
    const AccessUnit& au = es.aus[i];
    // The encoder's own samples carried no in-band parameter sets
    // (mf_test_media.mm append_annexb adds them to the Annex B copy).
    std::vector<u8> data = length_prefixed(es, au, hevc, false);
    CMBlockBufferRef bb = nullptr;
    CMBlockBufferCreateWithMemoryBlock(nullptr, nullptr, data.size(), nullptr, nullptr, 0, data.size(),
                                       kCMBlockBufferAssureMemoryNowFlag, &bb);
    CMBlockBufferReplaceDataBytes(data.data(), bb, 0, data.size());
    CMSampleTimingInfo t;
    t.duration = CMTimeMake(1, 30);
    t.presentationTimeStamp = CMTimeMake(static_cast<i64>(std::llround(static_cast<double>(au.pts) * 30 / 1e7)), 30);
    t.decodeTimeStamp = CMTimeMake(static_cast<i64>(std::llround(static_cast<double>(au.dts) * 30 / 1e7)), 30);
    const size_t sz = data.size();
    CMSampleBufferRef sb = nullptr;
    OSStatus st = CMSampleBufferCreateReady(nullptr, bb, fmt, 1, 1, &t, 1, &sz, &sb);
    CFRelease(bb);
    if (st) die("CMSampleBufferCreateReady " + std::to_string(st));
    CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, true);
    auto* d = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(att, 0);
    CFDictionarySetValue(d, kCMSampleAttachmentKey_NotSync, au.key ? kCFBooleanFalse : kCFBooleanTrue);
    CFDictionarySetValue(d, kCMSampleAttachmentKey_DependsOnOthers, au.key ? kCFBooleanFalse : kCFBooleanTrue);
    return sb;
}

CMSampleBufferRef audio_sample(const EsStream& a, usize i, CMAudioFormatDescriptionRef fmt) {
    const AccessUnit& au = a.aus[i];
    CMBlockBufferRef bb = nullptr;
    CMBlockBufferCreateWithMemoryBlock(nullptr, nullptr, au.size, nullptr, nullptr, 0, au.size,
                                       kCMBlockBufferAssureMemoryNowFlag, &bb);
    CMBlockBufferReplaceDataBytes(a.bytes.data() + au.offset, bb, 0, au.size);
    AudioStreamPacketDescription d = {0, 0, static_cast<UInt32>(au.size)};
    const AudioStreamBasicDescription* asbd = CMAudioFormatDescriptionGetStreamBasicDescription(fmt);
    const UInt32 fpp = a.frames_per_packet ? a.frames_per_packet : 1024;
    CMTime pts = CMTimeMake(static_cast<i64>(i) * fpp, static_cast<i32>(asbd->mSampleRate));
    CMSampleBufferRef sb = nullptr;
    OSStatus st = CMAudioSampleBufferCreateReadyWithPacketDescriptions(nullptr, bb, fmt, 1, pts, &d, &sb);
    CFRelease(bb);
    if (st) die("CMAudioSampleBufferCreateReadyWithPacketDescriptions " + std::to_string(st));
    return sb;
}

// tools/oracle_probe/mf_m0_media_gen.m write_mp4: same inputs, same session
// start, same interleaving loop.
std::vector<u8> write_avasset(const std::string& name, AVFileType type, const EsStream* v, bool hevc,
                              const EsStream* a) {
    @autoreleasepool {
        NSString* dir = [NSTemporaryDirectory() stringByAppendingPathComponent:
                                                    [NSString stringWithFormat:@"vitreo-m5-%d", getpid()]];
        [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
        NSString* path = [dir stringByAppendingPathComponent:[NSString stringWithUTF8String:name.c_str()]];
        [[NSFileManager defaultManager] removeItemAtPath:path error:nil];
        NSError* err = nil;
        AVAssetWriter* w = [AVAssetWriter assetWriterWithURL:[NSURL fileURLWithPath:path] fileType:type error:&err];
        if (!w) die("AVAssetWriter " + name + ": " + err.description.UTF8String);
        AVAssetWriterInput* vin = nil;
        AVAssetWriterInput* ain = nil;
        auto vfmt = v ? (CMFormatDescriptionRef)v->platform_format.get() : nullptr;
        auto afmt = a ? (CMAudioFormatDescriptionRef)a->platform_format.get() : nullptr;
        if (v) {
            if (!vfmt) die(name + ": video stream has no format description");
            vin = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:nil sourceFormatHint:vfmt];
            vin.expectsMediaDataInRealTime = NO;
            [w addInput:vin];
        }
        if (a) {
            if (!afmt) die(name + ": audio stream has no format description");
            ain = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio outputSettings:nil sourceFormatHint:afmt];
            ain.expectsMediaDataInRealTime = NO;
            [w addInput:ain];
        }
        if (![w startWriting]) die("startWriting " + name + ": " + w.error.description.UTF8String);
        [w startSessionAtSourceTime:kCMTimeZero];
        usize vi = 0, ai = 0;
        const usize vn = v ? v->aus.size() : 0, an = a ? a->aus.size() : 0;
        while (vi < vn || ai < an) {
            bool progressed = false;
            if (vi < vn && vin.readyForMoreMediaData) {
                CMSampleBufferRef sb = video_sample(*v, vi, vfmt, hevc);
                const BOOL ok = [vin appendSampleBuffer:sb];
                CFRelease(sb);
                if (!ok) die("append video " + name + ": " + w.error.description.UTF8String);
                ++vi;
                progressed = true;
            }
            if (ai < an && ain.readyForMoreMediaData) {
                CMSampleBufferRef sb = audio_sample(*a, ai, afmt);
                const BOOL ok = [ain appendSampleBuffer:sb];
                CFRelease(sb);
                if (!ok) die("append audio " + name);
                ++ai;
                progressed = true;
            }
            if (!progressed) [NSThread sleepForTimeInterval:0.002];
        }
        [vin markAsFinished];
        [ain markAsFinished];
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        [w finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
        dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
        if (w.status != AVAssetWriterStatusCompleted) die("finishWriting " + name + ": " + w.error.description.UTF8String);
        auto bytes = read_file(path);
        [[NSFileManager defaultManager] removeItemAtPath:path error:nil];
        return bytes;
    }
}

// ------------------------------------------------------------------ PCM content

/// A 1 kHz sine at -12 dBFS (channel k at 300*(k+1) Hz when per_channel).
double tone(u32 frame, u32 rate, u32 ch, bool per_channel) {
    const double hz = per_channel ? 300.0 * (ch + 1) : 1000.0;
    return 0.25 * std::sin(2.0 * M_PI * hz * frame / rate);
}

std::vector<u8> pcm_bytes(u32 rate, u16 channels, u16 bits, bool is_float, u32 frames, bool big_endian,
                          bool per_channel) {
    std::vector<u8> out;
    const u32 bps = bits / 8;
    out.reserve(static_cast<usize>(frames) * channels * bps);
    for (u32 n = 0; n < frames; ++n) {
        for (u32 c = 0; c < channels; ++c) {
            const double x = tone(n, rate, c, per_channel);
            u8 s[8]{};
            if (is_float) {
                const float fl = static_cast<float>(x);
                std::memcpy(s, &fl, 4);
            } else if (bits == 8) {
                s[0] = static_cast<u8>(std::lround(x * 127.0) + 128);  // WAVE 8-bit is unsigned
            } else {
                const i64 v = std::llround(x * static_cast<double>((1ll << (bits - 1)) - 1));
                for (u32 k = 0; k < bps; ++k) s[k] = static_cast<u8>(static_cast<u64>(v) >> (8 * k));
            }
            if (big_endian) std::reverse(s, s + bps);
            out.insert(out.end(), s, s + bps);
        }
    }
    return out;
}

std::vector<i16> pcm16_mono(u32 rate, u32 frames) {
    std::vector<i16> v(frames);
    for (u32 n = 0; n < frames; ++n) v[n] = static_cast<i16>(std::lround(tone(n, rate, 0, false) * 32767.0));
    return v;
}

// ITU-T G.711 mu-law (A.2 segment encoding): bias 0x84, clip 32635.
u8 mulaw(i16 pcm) {
    int s = pcm;
    const int sign = s < 0 ? 0x80 : 0;
    if (s < 0) s = -s;
    if (s > 32635) s = 32635;
    s += 0x84;
    int exponent = 7;
    for (int mask = 0x4000; (s & mask) == 0 && exponent > 0; mask >>= 1) --exponent;
    const int mantissa = (s >> (exponent + 3)) & 0x0F;
    return static_cast<u8>(~(sign | (exponent << 4) | mantissa));
}

// ------------------------------------------------------------------ MPEG audio

/// A frame of @p ref's header (padding off) carrying a tag at @p tag_at.
std::vector<u8> tag_frame(const EsStream& ref, usize tag_at, const std::vector<u8>& tag) {
    const AccessUnit& f0 = ref.aus[0];
    std::vector<u8> fr(ref.bytes.begin() + static_cast<long>(f0.offset),
                       ref.bytes.begin() + static_cast<long>(f0.offset + f0.size));
    fr[2] &= static_cast<u8>(~0x02);  // padding_bit 0
    // Frame size without padding (11172-3 2.4.3.1).
    usize size = f0.size;
    if (ref.aus.size() > 1) {
        usize mn = f0.size;
        for (const auto& au : ref.aus) mn = std::min(mn, au.size);
        size = mn;
    }
    fr.resize(size, 0);
    std::fill(fr.begin() + 4, fr.end(), 0);
    if (tag_at + tag.size() > fr.size()) die("tag does not fit in the frame");
    std::copy(tag.begin(), tag.end(), fr.begin() + static_cast<long>(tag_at));
    return fr;
}

void be32_put(std::vector<u8>& v, u32 x) {
    for (int s = 24; s >= 0; s -= 8) v.push_back(static_cast<u8>(x >> s));
}
void be16_put(std::vector<u8>& v, u32 x) { v.push_back(static_cast<u8>(x >> 8)); v.push_back(static_cast<u8>(x)); }

u32 lame_delay = 576, lame_padding = 1152 - 576;

/// "Info" (CBR Xing) header with frames, bytes, TOC, quality and a LAME
/// tag (encoder delay / padding, 12 bits each).
ContainerFile mp3_xing() {
    const EsStream& s = cached("mp3_44s");
    std::vector<u8> tag;
    put_tag(tag, "Info");
    be32_put(tag, 0x0F);  // frames | bytes | TOC | quality
    be32_put(tag, static_cast<u32>(s.aus.size()));
    be32_put(tag, static_cast<u32>(s.bytes.size()));
    for (int i = 0; i < 100; ++i) tag.push_back(static_cast<u8>(i * 256 / 100));
    be32_put(tag, 0);
    const char* ver = "LAME3.100";
    tag.insert(tag.end(), ver, ver + 9);
    tag.push_back(0x00);                 // tag revision 0, VBR method 0 (CBR reported as Info)
    tag.push_back(0x00);                 // lowpass
    be32_put(tag, 0);                    // peak
    be16_put(tag, 0);                    // radio replay gain
    be16_put(tag, 0);                    // audiophile replay gain
    tag.push_back(0);                    // encoding flags | ATH
    tag.push_back(128);                  // bitrate
    tag.push_back(static_cast<u8>(lame_delay >> 4));
    tag.push_back(static_cast<u8>(((lame_delay & 0xF) << 4) | (lame_padding >> 8)));
    tag.push_back(static_cast<u8>(lame_padding));
    tag.insert(tag.end(), 12, 0);  // misc, mp3 gain, preset, music length, music CRC, tag CRC
    // Side information of MPEG-1 stereo Layer III is 32 bytes (11172-3 2.4.1.7).
    ContainerFile f;
    f.name = "mp3_xing.mp3";
    f.bytes = tag_frame(s, 4 + 32, tag);
    f.bytes.insert(f.bytes.end(), s.bytes.begin(), s.bytes.end());
    std::ostringstream o;
    o << "id3v2=0 xing=" << s.aus.size() << " vbri=0 frames=" << s.aus.size() + 1 << " lame_delay=" << lame_delay
      << " lame_padding=" << lame_padding << '\n';
    f.facts = o.str();
    return f;
}

/// Fraunhofer VBRI header, always 32 bytes after the frame header.
ContainerFile mp3_vbri() {
    const EsStream& s = cached("mp3_44s");
    std::vector<u8> tag;
    put_tag(tag, "VBRI");
    be16_put(tag, 1);     // version
    be16_put(tag, 1105);  // delay
    be16_put(tag, 75);    // quality
    be32_put(tag, static_cast<u32>(s.bytes.size()));
    be32_put(tag, static_cast<u32>(s.aus.size()));
    const u32 entries = 10;
    be16_put(tag, entries);
    be16_put(tag, 1);  // scale
    be16_put(tag, 2);  // bytes per entry
    be16_put(tag, static_cast<u32>(s.aus.size() / entries));
    for (u32 i = 0; i < entries; ++i) {
        usize bytes = 0;
        for (usize k = i * (s.aus.size() / entries); k < (i + 1) * (s.aus.size() / entries); ++k) bytes += s.aus[k].size;
        be16_put(tag, static_cast<u32>(bytes));
    }
    ContainerFile f;
    f.name = "mp3_vbri.mp3";
    f.bytes = tag_frame(s, 4 + 32, tag);
    f.bytes.insert(f.bytes.end(), s.bytes.begin(), s.bytes.end());
    std::ostringstream o;
    o << "id3v2=0 xing=0 vbri=" << s.aus.size() << " frames=" << s.aus.size() + 1 << " lame_delay=0 lame_padding=0\n";
    f.facts = o.str();
    return f;
}

void syncsafe(std::vector<u8>& v, u32 n) {
    v.push_back(static_cast<u8>((n >> 21) & 0x7F));
    v.push_back(static_cast<u8>((n >> 14) & 0x7F));
    v.push_back(static_cast<u8>((n >> 7) & 0x7F));
    v.push_back(static_cast<u8>(n & 0x7F));
}

/// ID3v2.4 (500-byte tag, footer flag, no padding: id3v2.4.0-structure 3.4)
/// + frames + ID3v1 "TAG" (128 bytes) at the end.
ContainerFile mp3_id3() {
    const EsStream& s = cached("mp3_44s");
    std::vector<u8> t;
    const char* hdr = "ID3";
    t.insert(t.end(), hdr, hdr + 3);
    t.push_back(4);
    t.push_back(0);
    t.push_back(0x10);  // footer present
    syncsafe(t, 500);
    // TIT2 frame: 10-byte header + 490 bytes (UTF-8 encoding byte + text).
    put_tag(t, "TIT2");
    syncsafe(t, 490);
    t.push_back(0);
    t.push_back(0);
    t.push_back(3);
    for (int i = 0; i < 489; ++i) t.push_back(static_cast<u8>('a' + i % 26));
    const char* ftr = "3DI";
    t.insert(t.end(), ftr, ftr + 3);
    t.push_back(4);
    t.push_back(0);
    t.push_back(0x10);
    syncsafe(t, 500);
    ContainerFile f;
    f.name = "mp3_id3.mp3";
    f.bytes = t;
    f.bytes.insert(f.bytes.end(), s.bytes.begin(), s.bytes.end());
    std::vector<u8> v1(128, 0);
    v1[0] = 'T', v1[1] = 'A', v1[2] = 'G';
    const char* title = "vitreo";
    std::copy(title, title + 6, v1.begin() + 3);
    v1[127] = 12;  // genre
    f.bytes.insert(f.bytes.end(), v1.begin(), v1.end());
    std::ostringstream o;
    o << "id3v2=" << t.size() << " xing=0 vbri=0 frames=" << s.aus.size() << " id3v1=128\n";
    f.facts = o.str();
    return f;
}

std::string mpeg_facts(const EsStream& s) {
    std::ostringstream o;
    o << "id3v2=0 xing=0 vbri=0 frames=" << s.aus.size() << '\n';
    return o.str();
}

// ------------------------------------------------------------------ ADTS

std::string adts_facts(const EsStream& adts, u32 rate, u32 channels, u32 object_type) {
    std::ostringstream o;
    o << "adts frames=" << adts.aus.size() << " rate=" << rate << " channels=" << channels
      << " object_type=" << object_type << '\n';
    return o.str();
}

/// HE-AAC in ADTS: ADTS has no SBR signalling, so the header carries the
/// AAC LC core at half the output rate (implicit SBR, 14496-3 1.6.5.2).
ContainerFile aac_he_adts() {
    const EsStream& he = cached("aac_he48");
    // AudioSpecificConfig (14496-3 1.6.2.1): AOT 5 (SBR) with the extension
    // sampling frequency, or AOT 2 with a sync extension.
    const auto& c = he.config;
    if (c.size() < 2) die("aac_he48 config");
    int aot = c[0] >> 3;
    int sfi = ((c[0] & 7) << 1) | (c[1] >> 7);
    const int channels = (c[1] >> 3) & 0xF;
    static const u32 kRates[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
    if (aot == 5 || aot == 29) {
        // core rate = the samplingFrequencyIndex in the ASC (the core's rate)
        aot = 2;
    } else if (sfi == 3) {
        sfi = 6;  // explicit backward-compatible signalling: core at 24 kHz
    }
    EsStream raw = he;
    raw.config = {static_cast<u8>((aot << 3) | (sfi >> 1)), static_cast<u8>(((sfi & 1) << 7) | (channels << 3))};
    ContainerFile f;
    f.name = "aac_he.aac";
    const EsStream a = to_adts(raw);
    f.bytes = a.bytes;
    f.facts = adts_facts(a, kRates[sfi], static_cast<u32>(channels), 2) + "sbr=implicit output_rate=48000\n";
    return f;
}

// ------------------------------------------------------------------ ISO BMFF recipes

const EsStream& h264a() { return cached("h264_a"); }
const EsStream& aac48() { return cached("aac_lc48"); }

ContainerFile iso(const std::string& name, const std::vector<WTrack>& tracks, const WOptions& opt) {
    ContainerFile f;
    f.name = name;
    f.bytes = write_isobmff(tracks, opt);
    f.facts = describe_isobmff(f.bytes);
    return f;
}

std::vector<WTrack> av_tracks() {
    return {video_track(h264a(), 1, false, fourcc("avc1"), 176, 144), aac_track(aac48(), 2, 48000, 2)};
}

WTrack pcm_track(u32 code, u16 channels, u16 bits, u32 rate, const std::vector<u8>& data) {
    WTrack t;
    t.id = 1;
    t.handler = fourcc("soun");
    t.timescale = rate;
    t.sample_entries.push_back(pcm_entry(code, channels, bits, rate));
    t.samples_per_chunk = 1024;
    const usize frame = static_cast<usize>(channels) * (bits / 8);
    for (usize o = 0; o + frame <= data.size(); o += frame) {
        WSample s;
        s.data.assign(data.begin() + static_cast<long>(o), data.begin() + static_cast<long>(o + frame));
        s.duration = 1;
        t.samples.push_back(std::move(s));
    }
    return t;
}

WOptions qt_options() {
    WOptions o;
    o.major_brand = fourcc("qt  ");
    o.compatible = {fourcc("qt  ")};
    return o;
}

ContainerFile wave_file(const std::string& name, u16 tag, u16 ch, u32 rate, u16 bits, u16 align, u32 avg, u32 mask,
                        const std::vector<u8>& extra, const std::vector<u8>& data, u32 fact, bool odd) {
    ContainerFile f;
    f.name = name;
    f.bytes = write_wave(tag, ch, rate, bits, align, avg, mask, extra, data, fact, odd);
    // data chunk offset: find "data" after "WAVE"
    usize off = 12;
    while (off + 8 <= f.bytes.size()) {
        const u32 sz = u32{f.bytes[off + 4]} | (u32{f.bytes[off + 5]} << 8) | (u32{f.bytes[off + 6]} << 16) |
                       (u32{f.bytes[off + 7]} << 24);
        if (std::equal(f.bytes.begin() + static_cast<long>(off), f.bytes.begin() + static_cast<long>(off + 4), "data"))
            break;
        off += 8 + sz + (sz & 1);
    }
    std::ostringstream o;
    o << "fmt_tag=" << tag << " channels=" << ch << " rate=" << rate << " bits=" << bits << " block_align=" << align
      << " data=" << off + 8 << ',' << data.size() << '\n';
    f.facts = o.str();
    return f;
}

ContainerFile generate(const std::string& name) {
    auto avasset = [&](AVFileType type, const EsStream* v, const EsStream* a) {
        ContainerFile f;
        f.name = name;
        f.bytes = write_avasset(name, type, v, false, a);
        f.facts = describe_isobmff(f.bytes);
        return f;
    };
    if (name == "av.mp4") return avasset(AVFileTypeMPEG4, &h264a(), &aac48());
    if (name == "v.mp4") return avasset(AVFileTypeMPEG4, &h264a(), nullptr);
    if (name == "a.m4a") return avasset(AVFileTypeAppleM4A, nullptr, &aac48());
    if (name == "v1080.mp4") return avasset(AVFileTypeMPEG4, &cached("h264_1080"), nullptr);
    if (name == "clip.3gp") return avasset(AVFileType3GPP, &h264a(), &aac48());
    if (name == "hevc.mp4")
        return iso(name, {video_track(cached("hevc_a"), 1, true, fourcc("hvc1"), 176, 144), aac_track(aac48(), 2, 48000, 2)},
                   WOptions{});
    if (name == "avc3.mp4") return iso(name, {video_track(h264a(), 1, false, fourcc("avc3"), 176, 144)}, WOptions{});
    if (name == "frag.mp4" || name == "frag_sidx.mp4") {
        WOptions o;
        o.fragmented = true;
        o.samples_per_fragment = 12;
        o.sidx = name == "frag_sidx.mp4";
        o.compatible = {fourcc("isom"), fourcc("iso6"), fourcc("avc1"), fourcc("mp41")};
        return iso(name, av_tracks(), o);
    }
    if (name == "elst.mp4") {
        // 0.5 s empty edit, then the media from its first composition time
        // (the reorder delay) to the end.
        WTrack v = video_track(h264a(), 1, false, fourcc("avc1"), 176, 144);
        const i64 delay = video_reorder_delay(h264a()) * 1000;
        v.edits = {{500, -1, 0x10000}, {static_cast<i64>(v.samples.size()) * 1000 * 1000 / 30000, delay, 0x10000}};
        return iso(name, {v}, WOptions{});
    }
    if (name == "rot90.mp4") {
        WTrack v = video_track(h264a(), 1, false, fourcc("avc1"), 176, 144);
        v.matrix = {0, 0x10000, 0, -0x10000, 0, 0, static_cast<i32>(144u << 16), 0, 0x40000000};
        return iso(name, {v}, WOptions{});
    }
    if (name == "pcm_twos.mov" || name == "pcm_sowt.mov") {
        const bool be = name == "pcm_twos.mov";
        return iso(name, {pcm_track(fourcc(be ? "twos" : "sowt"), 2, 16, 48000, pcm_bytes(48000, 2, 16, false, 24000, be, false))},
                   qt_options());
    }
    if (name == "ulaw.mov") {
        std::vector<u8> d;
        for (i16 s : pcm16_mono(8000, 4000)) d.push_back(mulaw(s));
        return iso(name, {pcm_track(fourcc("ulaw"), 1, 8, 8000, d)}, qt_options());
    }
    if (name == "unknown_entry.mp4") {
        WTrack v = video_track(h264a(), 1, false, fourcc("avc1"), 176, 144);
        v.sample_entries = {plain_visual_entry(fourcc("xyz1"), 176, 144)};
        return iso(name, {v}, WOptions{});
    }
    if (name == "text_track.mp4") {
        WTrack t;
        t.id = 2;
        t.handler = fourcc("text");
        t.timescale = 1000;
        t.sample_entries.push_back(tx3g_entry());
        for (int i = 0; i < 4; ++i) {
            WSample s;
            const std::string text = "line " + std::to_string(i);
            s.data = {0, static_cast<u8>(text.size())};
            s.data.insert(s.data.end(), text.begin(), text.end());
            s.duration = 200;
            t.samples.push_back(std::move(s));
        }
        return iso(name, {video_track(h264a(), 1, false, fourcc("avc1"), 176, 144), t}, WOptions{});
    }
    if (name == "adts_in.mp4") {
        // mp4a/esds AAC whose samples carry their ADTS headers.
        const EsStream a = to_adts(aac48());
        WTrack t = aac_track(aac48(), 1, 48000, 2);
        for (usize i = 0; i < t.samples.size(); ++i)
            t.samples[i].data.assign(a.bytes.begin() + static_cast<long>(a.aus[i].offset),
                                     a.bytes.begin() + static_cast<long>(a.aus[i].offset + a.aus[i].size));
        return iso(name, {t}, WOptions{});
    }
    if (name == "mp3_in.mp4") {
        const EsStream& m = cached("mp3_44s");
        WTrack t;
        t.id = 1;
        t.handler = fourcc("soun");
        t.timescale = 44100;
        t.sample_entries.push_back(mp4a_entry(0x6B, {}, 2, 44100));
        for (const auto& au : m.aus) {
            WSample s;
            s.data.assign(m.bytes.begin() + static_cast<long>(au.offset), m.bytes.begin() + static_cast<long>(au.offset + au.size));
            s.duration = 1152;
            t.samples.push_back(std::move(s));
        }
        return iso(name, {t}, WOptions{});
    }
    if (name == "co64.mp4" || name == "stz2.mp4" || name == "moov_last.mp4") {
        WOptions o;
        o.co64 = name == "co64.mp4";
        o.stz2 = name == "stz2.mp4";
        o.moov_last = name == "moov_last.mp4";
        return iso(name, av_tracks(), o);
    }
    if (name == "multi_stsd.mp4") {
        // h264_a (24 frames, entry 1, 176x144) then h264_b (12 frames, entry 2, 320x240).
        WTrack v = video_track(h264a(), 1, false, fourcc("avc1"), 176, 144);
        WTrack b = video_track(cached("h264_b"), 1, false, fourcc("avc1"), 320, 240);
        const i32 shift = static_cast<i32>(video_reorder_delay(h264a())) - static_cast<i32>(video_reorder_delay(cached("h264_b")));
        for (auto& s : b.samples) {
            s.entry_index = 2;
            s.cts_offset += shift * 1000;
            if (s.cts_offset < 0) die("multi_stsd composition offset");
            v.samples.push_back(std::move(s));
        }
        v.sample_entries.push_back(b.sample_entries[0]);
        return iso(name, {v}, WOptions{});
    }
    if (name == "trunc_moov.mp4") {
        // av.mp4 (AVAssetWriter puts moov after mdat) cut in the middle of moov.
        const ContainerFile& av = container("av.mp4");
        const auto top = children(av.bytes, 0, av.bytes.size());
        const BoxRef* moov = find(top, "moov");
        if (!moov) die("av.mp4 has no moov");
        ContainerFile f;
        f.name = name;
        f.bytes.assign(av.bytes.begin(), av.bytes.begin() + static_cast<long>(moov->start + (moov->end - moov->start) / 2));
        f.facts = describe_isobmff(f.bytes) + "cut=" + std::to_string(f.bytes.size()) + " inside=moov\n";
        return f;
    }
    if (name == "trunc_mdat.mp4") {
        // The av tracks with moov first, cut at 60 % of mdat.
        WLayout lay;
        std::vector<u8> full = write_isobmff(av_tracks(), WOptions{}, &lay);
        const auto top = children(full, 0, full.size());
        const BoxRef* mdat = find(top, "mdat");
        const usize cut = mdat->body + (mdat->end - mdat->body) * 6 / 10;
        ContainerFile f;
        f.name = name;
        f.bytes.assign(full.begin(), full.begin() + static_cast<long>(cut));
        f.facts = describe_isobmff(full) + "cut=" + std::to_string(cut) + " inside=mdat\n";
        return f;
    }
    if (name == "gap.mp4") {
        // Audio: 0.64 s of media, a 1 s empty edit, then the rest.
        WTrack a = aac_track(aac48(), 2, 48000, 2);
        const i64 media = static_cast<i64>(a.samples.size()) * 1024;
        const i64 half = 30 * 1024;
        a.edits = {{half * 1000 / 48000, 0, 0x10000}, {1000, -1, 0x10000}, {(media - half) * 1000 / 48000, half, 0x10000}};
        return iso(name, {video_track(h264a(), 1, false, fourcc("avc1"), 176, 144), a}, WOptions{});
    }
    if (name == "aac_lc48.aac") {
        ContainerFile f;
        f.name = name;
        const EsStream& a = cached("aac_lc48.adts");
        f.bytes = a.bytes;
        f.facts = adts_facts(a, 48000, 2, 2);
        return f;
    }
    if (name == "aac_he.aac") return aac_he_adts();
    if (name == "mp3_44s.mp3" || name == "mp2_48s.mp2") {
        const EsStream& m = cached(name.substr(0, name.find('.')));
        ContainerFile f;
        f.name = name;
        f.bytes = m.bytes;
        f.facts = mpeg_facts(m);
        return f;
    }
    if (name == "mp3_xing.mp3") return mp3_xing();
    if (name == "mp3_vbri.mp3") return mp3_vbri();
    if (name == "mp3_id3.mp3") return mp3_id3();
    if (name == "pcm16.wav")
        return wave_file(name, 1, 2, 44100, 16, 4, 176400, 0, {}, pcm_bytes(44100, 2, 16, false, 22050, false, false), 0, false);
    if (name == "pcm8.wav")
        return wave_file(name, 1, 1, 22050, 8, 1, 22050, 0, {}, pcm_bytes(22050, 1, 8, false, 11025, false, false), 0, false);
    if (name == "pcm24.wav")
        return wave_file(name, 1, 2, 48000, 24, 6, 288000, 0, {}, pcm_bytes(48000, 2, 24, false, 24000, false, false), 0, false);
    if (name == "float32.wav")
        return wave_file(name, 3, 2, 48000, 32, 8, 384000, 0, {}, pcm_bytes(48000, 2, 32, true, 24000, false, false), 24000,
                         false);
    if (name == "ext51.wav")
        return wave_file(name, 0xFFFE, 6, 48000, 16, 12, 576000, 0x3F, {}, pcm_bytes(48000, 6, 16, false, 24000, false, true),
                         0, false);
    if (name == "ima_adpcm.wav") {
        const u16 block = 512;
        u32 spb = 0;
        const auto pcm = pcm16_mono(22050, 11025);
        const auto data = ima_adpcm_encode(pcm, block, spb);
        std::vector<u8> extra;
        put16le(extra, spb);  // IMAADPCMWAVEFORMAT.wSamplesPerBlock
        const u32 avg = static_cast<u32>(u64{22050} * block / spb);
        return wave_file(name, 0x11, 1, 22050, 4, block, avg, 0, extra, data, static_cast<u32>(pcm.size()), false);
    }
    if (name == "mp3.wav") {
        const EsStream& m = cached("mp3_44s");
        // MPEGLAYER3WAVEFORMAT tail (mmreg.h): wID, fdwFlags, nBlockSize,
        // nFramesPerBlock, nCodecDelay.
        std::vector<u8> extra;
        put16le(extra, 1);     // MPEGLAYER3_ID_MPEG
        put32le(extra, 0);     // MPEGLAYER3_FLAG_PADDING_ISO
        put16le(extra, 418);   // nBlockSize
        put16le(extra, 1);     // nFramesPerBlock
        put16le(extra, 1393);  // nCodecDelay
        return wave_file(name, 0x55, 2, 44100, 0, 1, 16000, 0, extra, m.bytes, static_cast<u32>(m.aus.size() * 1152), false);
    }
    if (name == "odd_chunks.wav") {
        auto d = pcm_bytes(22050, 1, 8, false, 11025, false, false);  // odd byte count
        return wave_file(name, 1, 1, 22050, 8, 1, 22050, 0, {}, d, 0, true);
    }
    if (name == "garbage.bin") {
        ContainerFile f;
        f.name = name;
        f.bytes = make_garbage().bytes;
        return f;
    }
    die("unknown container " + name);
}

}  // namespace

std::vector<u8> write_wave(u16 format_tag, u16 channels, u32 rate, u16 bits, u16 block_align, u32 avg_bytes,
                           u32 channel_mask, std::span<const u8> extra, std::span<const u8> data, u32 fact_samples,
                           bool odd_chunks) {
    std::vector<u8> fmt;
    put16le(fmt, format_tag);
    put16le(fmt, channels);
    put32le(fmt, rate);
    put32le(fmt, avg_bytes);
    put16le(fmt, block_align);
    put16le(fmt, bits);
    if (format_tag == 0xFFFE) {
        // WAVEFORMATEXTENSIBLE: cbSize 22, wValidBitsPerSample, dwChannelMask, SubFormat.
        put16le(fmt, 22);
        put16le(fmt, bits);
        put32le(fmt, channel_mask);
        // KSDATAFORMAT_SUBTYPE_PCM {00000001-0000-0010-8000-00AA00389B71} (ksmedia.h)
        put32le(fmt, 1);
        put16le(fmt, 0);
        put16le(fmt, 0x10);
        const u8 tail[8] = {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
        fmt.insert(fmt.end(), tail, tail + 8);
    } else if (format_tag != 1 || !extra.empty()) {
        put16le(fmt, static_cast<u32>(extra.size()));
        fmt.insert(fmt.end(), extra.begin(), extra.end());
    }
    std::vector<u8> body;
    put_tag(body, "WAVE");
    auto chunk = [&](const char* id, std::span<const u8> payload) {
        put_tag(body, id);
        put32le(body, static_cast<u32>(payload.size()));
        body.insert(body.end(), payload.begin(), payload.end());
        if (payload.size() & 1) body.push_back(0);  // RIFF pad byte
    };
    chunk("fmt ", fmt);
    if (fact_samples) {
        std::vector<u8> fact;
        put32le(fact, fact_samples);
        chunk("fact", fact);
    }
    if (odd_chunks) {
        std::vector<u8> list;
        put_tag(list, "INFO");
        put_tag(list, "INAM");
        put32le(list, 5);
        const char* t = "test";
        list.insert(list.end(), t, t + 5);  // 5 bytes incl. NUL: odd sub-chunk, unpadded so LIST is odd
        chunk("LIST", list);
    }
    chunk("data", data);
    std::vector<u8> out;
    put_tag(out, "RIFF");
    put32le(out, static_cast<u32>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

std::vector<u8> ima_adpcm_encode(std::span<const i16> pcm, u16 block_align, u32& samples_per_block) {
    // IMA ADPCM step size and index adjustment tables (IMA Recommended
    // Practices 1992, Appendix: "step size table", "index table").
    static constexpr i16 kStep[89] = {
        7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
        31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
        130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
        544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
        2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
        9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
    static constexpr int kIndex[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
    // Mono block: 4-byte header (sample, index, reserved) then 2 samples per byte.
    samples_per_block = (block_align - 4u) * 2u + 1u;
    std::vector<u8> out;
    int index = 0;
    for (usize at = 0; at < pcm.size(); at += samples_per_block) {
        int pred = pcm[at];
        out.push_back(static_cast<u8>(pred & 0xFF));
        out.push_back(static_cast<u8>((pred >> 8) & 0xFF));
        out.push_back(static_cast<u8>(index));
        out.push_back(0);
        u8 pending = 0;
        bool low = true;
        for (u32 k = 1; k < samples_per_block; ++k) {
            const usize i = at + k;
            const int sample = i < pcm.size() ? pcm[i] : 0;
            int step = kStep[index];
            int diff = sample - pred;
            int code = 0;
            if (diff < 0) code = 8, diff = -diff;
            int vpdiff = step >> 3;
            if (diff >= step) code |= 4, diff -= step, vpdiff += step;
            step >>= 1;
            if (diff >= step) code |= 2, diff -= step, vpdiff += step;
            step >>= 1;
            if (diff >= step) code |= 1, vpdiff += step;
            pred += (code & 8) ? -vpdiff : vpdiff;
            pred = std::clamp(pred, -32768, 32767);
            index = std::clamp(index + kIndex[code], 0, 88);
            if (low) pending = static_cast<u8>(code);
            else out.push_back(static_cast<u8>(pending | (code << 4)));
            low = !low;
        }
    }
    return out;
}

std::vector<std::string> container_names() {
    return {"av.mp4",        "v.mp4",        "a.m4a",        "v1080.mp4",     "hevc.mp4",       "avc3.mp4",
            "frag.mp4",      "frag_sidx.mp4", "elst.mp4",    "rot90.mp4",     "pcm_twos.mov",   "pcm_sowt.mov",
            "ulaw.mov",      "unknown_entry.mp4", "text_track.mp4", "adts_in.mp4", "mp3_in.mp4", "co64.mp4",
            "stz2.mp4",      "multi_stsd.mp4", "trunc_moov.mp4", "trunc_mdat.mp4", "moov_last.mp4", "clip.3gp",
            "aac_lc48.aac",  "aac_he.aac",   "mp3_44s.mp3",  "mp3_xing.mp3",  "mp3_vbri.mp3",   "mp3_id3.mp3",
            "mp2_48s.mp2",   "pcm16.wav",    "pcm8.wav",     "pcm24.wav",     "float32.wav",    "ext51.wav",
            "ima_adpcm.wav", "mp3.wav",      "odd_chunks.wav", "gap.mp4",     "garbage.bin"};
}

const ContainerFile& container(const std::string& name) {
    static std::recursive_mutex mu;
    static std::map<std::string, std::unique_ptr<ContainerFile>> files;
    std::lock_guard<std::recursive_mutex> lock(mu);
    auto it = files.find(name);
    if (it != files.end()) return *it->second;
    auto f = std::make_unique<ContainerFile>(generate(name));
    const ContainerFile& ref = *f;
    files.emplace(name, std::move(f));
    return ref;
}

bool write_containers(const std::string& dir) {
    [[NSFileManager defaultManager] createDirectoryAtPath:[NSString stringWithUTF8String:dir.c_str()]
                              withIntermediateDirectories:YES
                                               attributes:nil
                                                    error:nil];
    bool ok = true;
    for (const auto& n : container_names()) {
        const ContainerFile& f = container(n);
        std::ofstream o(dir + "/" + n, std::ios::binary);
        o.write(reinterpret_cast<const char*>(f.bytes.data()), static_cast<std::streamsize>(f.bytes.size()));
        ok &= static_cast<bool>(o);
        if (!f.facts.empty()) {
            std::ofstream fo(dir + "/" + n + ".facts");
            fo << f.facts;
            ok &= static_cast<bool>(fo);
        }
    }
    return ok;
}

}  // namespace vitreo::mediatest
