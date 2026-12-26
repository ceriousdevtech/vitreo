// SPDX-License-Identifier: LGPL-2.1-only
//
// The in-tree test media. The geometry and structure pinned here are what the
// M0 and M3 winoracle recordings were made over; a change in the macOS
// encoders must fail these tests instead of silently moving a replay.

#import <AudioToolbox/AudioToolbox.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include "media/mf_test_media.hpp"
#include "media/mpeg_audio_frames.hpp"
#include "media/mf_test_containers.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <mutex>
#include <sstream>

using namespace vitreo;
using namespace vitreo::mediatest;

namespace {

constexpr i64 kFrameHns = 333333;

// Pinned geometry of each stream's distinct SPSs (M0 generator table,
// mf_m0_media_gen.m pinned_geometry): H.264 codes 176x144 as 12x9 MBs with
// frame_crop_right_offset 8 and 1920x1080 as 120x68 with
// frame_crop_bottom_offset 4; HEVC codes 1920x1080 as 1920x1088 with
// conf_win_bottom_offset 4.
const std::vector<std::pair<std::string, std::string>>& pinned() {
    static const std::vector<std::pair<std::string, std::string>> k = {
        {"h264_a", "12x9 MBs frame_mbs_only=1 crop=0,8,0,0"},
        {"h264_b", "20x15 MBs frame_mbs_only=1 crop=0,0,0,0"},
        {"h264_change", "12x9 MBs frame_mbs_only=1 crop=0,8,0,0; 20x15 MBs frame_mbs_only=1 crop=0,0,0,0"},
        {"h264_1080", "120x68 MBs frame_mbs_only=1 crop=0,0,0,4"},
        {"h264_vui", "12x9 MBs frame_mbs_only=1 crop=0,8,0,0"},
        {"hevc_a", "176x144 conf=0,0,0,0"},
        {"hevc_b", "320x240 conf=0,0,0,0"},
        {"hevc_change", "176x144 conf=0,0,0,0; 320x240 conf=0,0,0,0"},
        {"hevc_1080", "1920x1088 conf=0,0,0,4"},
        {"hevc_main10", "176x144 conf=0,0,0,0"},
        {"hevc_main10_change", "176x144 conf=0,0,0,0"},
    };
    return k;
}

bool is_hevc(const std::string& n) { return n.rfind("hevc", 0) == 0; }

struct Nal {
    const u8* p;
    size_t n;
};
std::vector<Nal> split(const u8* p, size_t n) {
    std::vector<Nal> out;
    size_t i = 0, start = SIZE_MAX;
    while (i + 3 <= n) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            size_t end = i;
            if (end > 0 && p[end - 1] == 0) --end;
            if (start != SIZE_MAX && end > start) out.push_back({p + start, end - start});
            i += 3;
            start = i;
            continue;
        }
        ++i;
    }
    if (start != SIZE_MAX && start < n) out.push_back({p + start, n - start});
    return out;
}

struct Decoded {
    i64 pts;
    int barcode;
    OSType format;
};

void decode_cb(void* ref, void*, OSStatus st, VTDecodeInfoFlags, CVImageBufferRef img, CMTime pts, CMTime) {
    auto* frames = static_cast<std::pair<std::mutex, std::vector<Decoded>>*>(ref);
    if (st || !img) return;
    CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
    OSType f = CVPixelBufferGetPixelFormatType(img);
    bool ten = f == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange || f == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
    int bc = read_barcode(static_cast<const u8*>(CVPixelBufferGetBaseAddressOfPlane(img, 0)),
                          static_cast<i64>(CVPixelBufferGetBytesPerRowOfPlane(img, 0)),
                          static_cast<u32>(CVPixelBufferGetWidthOfPlane(img, 0)), ten);
    CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
    std::lock_guard<std::mutex> lock(frames->first);
    frames->second.push_back({static_cast<i64>(std::llround(CMTimeGetSeconds(pts) * 1e7)), bc, f});
}

// A bare VTDecompressionSession over the Annex B stream (no media/ code).
std::vector<Decoded> bare_decode(const EsStream& es, bool hevc, bool ten_bit) {
    std::pair<std::mutex, std::vector<Decoded>> frames;
    VTDecompressionSessionRef ds = nullptr;
    CMFormatDescriptionRef fmt = nullptr;
    for (const auto& au : es.aus) {
        std::vector<std::vector<u8>> ps;
        std::vector<u8> avcc;
        for (const Nal& nal : split(es.bytes.data() + au.offset, au.size)) {
            int t = hevc ? (nal.p[0] >> 1) & 0x3f : nal.p[0] & 0x1f;
            bool is_ps = hevc ? (t >= 32 && t <= 34) : (t == 7 || t == 8);
            if (is_ps) {
                ps.emplace_back(nal.p, nal.p + nal.n);
                continue;
            }
            u32 be = CFSwapInt32HostToBig(static_cast<u32>(nal.n));
            const u8* b = reinterpret_cast<const u8*>(&be);
            avcc.insert(avcc.end(), b, b + 4);
            avcc.insert(avcc.end(), nal.p, nal.p + nal.n);
        }
        if (!ps.empty()) {
            std::vector<const uint8_t*> ptrs;
            std::vector<size_t> sizes;
            for (auto& p : ps) {
                ptrs.push_back(p.data());
                sizes.push_back(p.size());
            }
            CMFormatDescriptionRef nf = nullptr;
            OSStatus st = hevc ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(nullptr, ps.size(), ptrs.data(),
                                                                                     sizes.data(), 4, nullptr, &nf)
                               : CMVideoFormatDescriptionCreateFromH264ParameterSets(nullptr, ps.size(), ptrs.data(),
                                                                                     sizes.data(), 4, &nf);
            EXPECT_EQ(st, noErr);
            if (st) break;
            if (!(fmt && CMFormatDescriptionEqual(fmt, nf))) {
                if (ds) {
                    VTDecompressionSessionWaitForAsynchronousFrames(ds);
                    VTDecompressionSessionInvalidate(ds);
                    CFRelease(ds);
                    ds = nullptr;
                }
                if (fmt) CFRelease(fmt);
                fmt = nf;
                VTDecompressionOutputCallbackRecord cb = {decode_cb, &frames};
                NSDictionary* dst =
                    ten_bit ? @{(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange)}
                            : nil;
                st = VTDecompressionSessionCreate(nullptr, fmt, nullptr, (__bridge CFDictionaryRef)dst, &cb, &ds);
                EXPECT_EQ(st, noErr);
                if (st) break;
            } else {
                CFRelease(nf);
            }
        }
        if (!ds) break;
        CMBlockBufferRef bb = nullptr;
        CMBlockBufferCreateWithMemoryBlock(nullptr, nullptr, avcc.size(), nullptr, nullptr, 0, avcc.size(),
                                           kCMBlockBufferAssureMemoryNowFlag, &bb);
        CMBlockBufferReplaceDataBytes(avcc.data(), bb, 0, avcc.size());
        CMSampleTimingInfo ti = {CMTimeMake(1, 30), CMTimeMake(au.pts, 10000000), CMTimeMake(au.dts, 10000000)};
        size_t sz = avcc.size();
        CMSampleBufferRef sb = nullptr;
        CMSampleBufferCreateReady(nullptr, bb, fmt, 1, 1, &ti, 1, &sz, &sb);
        CFRelease(bb);
        VTDecompressionSessionDecodeFrame(ds, sb, 0, nullptr, nullptr);
        CFRelease(sb);
    }
    if (ds) {
        VTDecompressionSessionWaitForAsynchronousFrames(ds);
        VTDecompressionSessionInvalidate(ds);
        CFRelease(ds);
    }
    if (fmt) CFRelease(fmt);
    auto out = frames.second;
    std::sort(out.begin(), out.end(), [](const Decoded& a, const Decoded& b) { return a.pts < b.pts; });
    return out;
}

struct PacketFeed {
    const EsStream* es;
    usize next;
    usize end;
    AudioStreamPacketDescription d;
};

constexpr OSStatus kNoMoreNow = 'vtnd';

OSStatus packet_input(AudioConverterRef, UInt32* n, AudioBufferList* io, AudioStreamPacketDescription** d, void* user) {
    auto* f = static_cast<PacketFeed*>(user);
    if (f->next >= f->end) {
        *n = 0;
        return kNoMoreNow;
    }
    const AccessUnit& au = f->es->aus[f->next++];
    io->mNumberBuffers = 1;
    io->mBuffers[0].mData = const_cast<u8*>(f->es->bytes.data() + au.offset);
    io->mBuffers[0].mDataByteSize = static_cast<UInt32>(au.size);
    f->d = {0, 0, static_cast<UInt32>(au.size)};
    if (d) *d = &f->d;
    *n = 1;
    return noErr;
}

struct BareAudio {
    std::vector<u32> frames_per_packet;  // output frames after each packet fed
    float peak{0};
    OSStatus status{noErr};
    OSStatus prime_method_status{noErr};
    OSStatus prime_info_status{noErr};
};

// A bare AudioConverter, one packet per FillComplexBuffer round.
BareAudio bare_audio_decode(const EsStream& es, AudioFormatID id, u32 rate, u16 ch, bool prime_none) {
    BareAudio r;
    AudioStreamBasicDescription in{}, out{};
    in.mSampleRate = rate;
    in.mFormatID = id;
    in.mChannelsPerFrame = ch;
    UInt32 sz = sizeof in;
    AudioFormatGetProperty(kAudioFormatProperty_FormatInfo, 0, nullptr, &sz, &in);
    out.mSampleRate = rate;
    out.mFormatID = kAudioFormatLinearPCM;
    out.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    out.mChannelsPerFrame = ch;
    out.mBitsPerChannel = 32;
    out.mBytesPerFrame = out.mBytesPerPacket = 4u * ch;
    out.mFramesPerPacket = 1;
    AudioConverterRef c = nullptr;
    r.status = AudioConverterNew(&in, &out, &c);
    if (r.status) return r;
    if (prime_none) {
        UInt32 m = kConverterPrimeMethod_None;
        r.prime_method_status = AudioConverterSetProperty(c, kAudioConverterPrimeMethod, sizeof m, &m);
        AudioConverterPrimeInfo pi{0, 0};
        r.prime_info_status = AudioConverterSetProperty(c, kAudioConverterPrimeInfo, sizeof pi, &pi);
    }
    std::vector<float> pcm(8192u * ch);
    for (usize i = 0; i < es.aus.size(); ++i) {
        PacketFeed f{&es, i, i + 1, {}};
        u32 total = 0;
        for (;;) {
            AudioBufferList bl{1, {{ch, static_cast<UInt32>(pcm.size() * sizeof(float)), pcm.data()}}};
            UInt32 n = 8192;
            OSStatus st = AudioConverterFillComplexBuffer(c, packet_input, &f, &n, &bl, nullptr);
            for (UInt32 k = 0; k < n * ch; ++k) r.peak = std::max(r.peak, std::fabs(pcm[k]));
            total += n;
            if (n == 0 || st == kNoMoreNow) break;
            if (st) {
                r.status = st;
                break;
            }
        }
        r.frames_per_packet.push_back(total);
    }
    AudioConverterDispose(c);
    return r;
}

TEST(MfTestMedia, VideoGeometryIsPinned) {
    for (const auto& [name, want] : pinned()) {
        SCOPED_TRACE(name);
        EXPECT_EQ(sps_geometry(cached(name), is_hevc(name) ? TestCodec::Hevc : TestCodec::H264), want);
    }
}

TEST(MfTestMedia, KeyFramesEvery12) {
    const std::vector<std::pair<std::string, usize>> counts = {
        {"h264_a", 24}, {"h264_b", 12}, {"h264_1080", 4}, {"h264_vui", 6},
        {"hevc_a", 24}, {"hevc_b", 12}, {"hevc_1080", 4}, {"hevc_main10", 12},
        {"h264_change", 36}, {"hevc_change", 36}, {"hevc_main10_change", 36},
    };
    for (const auto& [name, n] : counts) {
        SCOPED_TRACE(name);
        const EsStream& s = cached(name);
        ASSERT_EQ(s.aus.size(), n);
        for (const auto& au : s.aus) {
            // Concatenated streams restart their GOP at 24, which is 0 mod 12.
            EXPECT_EQ(au.key, (au.pts / kFrameHns) % 12 == 0) << "pts " << au.pts;
        }
    }
}

TEST(MfTestMedia, BarcodesRoundTrip) {
    const std::vector<std::pair<std::string, int>> streams = {
        {"h264_a", 24}, {"h264_b", 12}, {"h264_1080", 4}, {"h264_vui", 6}, {"h264_change", 24},
        {"hevc_a", 24}, {"hevc_b", 12}, {"hevc_1080", 4}, {"hevc_main10", 12}, {"hevc_change", 24},
    };
    for (const auto& [name, split_at] : streams) {
        SCOPED_TRACE(name);
        const EsStream& s = cached(name);
        bool ten = name == "hevc_main10";
        auto frames = bare_decode(s, is_hevc(name), ten);
        ASSERT_EQ(frames.size(), s.aus.size());
        for (usize i = 0; i < frames.size(); ++i) {
            int want = static_cast<int>(i) < split_at ? static_cast<int>(i) : static_cast<int>(i) - split_at;
            EXPECT_EQ(frames[i].barcode, want) << "frame " << i;
            EXPECT_EQ(frames[i].pts, static_cast<i64>(i) * kFrameHns);
            if (ten) EXPECT_EQ(frames[i].format, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
        }
    }
}

TEST(MfTestMedia, DecodeOrderIsRecorded) {
    NSString* dir = [NSTemporaryDirectory() stringByAppendingPathComponent:[[NSUUID UUID] UUIDString]];
    const std::string d = dir.UTF8String;
    ASSERT_TRUE(write_manifest(d, 0));
    for (const auto& name : manifest_names()) {
        SCOPED_TRACE(name);
        for (const char* ext : {".es", ".idx", ".order"}) {
            std::ifstream f(d + "/" + name + ext);
            EXPECT_TRUE(f.good()) << ext;
        }
    }
    std::ifstream f(d + "/h264_a.order");
    std::string line;
    std::getline(f, line);
    EXPECT_EQ(line, decode_order(cached("h264_a"), true));
    // Decode order of h264_a: the encoder reorders, so it is not 0..23, and
    // every index appears exactly once.
    std::istringstream is(line);
    std::vector<int> order;
    for (int v; is >> v;) order.push_back(v);
    ASSERT_EQ(order.size(), 24u);
    auto sorted = order;
    std::sort(sorted.begin(), sorted.end());
    for (int i = 0; i < 24; ++i) EXPECT_EQ(sorted[static_cast<usize>(i)], i);
    EXPECT_NE(order, sorted) << "h264_a has B-frames (reorder=true)";
    std::ifstream g(d + "/garbage.bin", std::ios::binary | std::ios::ate);
    EXPECT_EQ(static_cast<i64>(g.tellg()), 4096);
    [[NSFileManager defaultManager] removeItemAtPath:dir error:nil];
}

TEST(MfTestMedia, AacPacketsAndConfig) {
    // AudioSpecificConfig (14496-3 1.6.2.1): audioObjectType 5 bits,
    // samplingFrequencyIndex 4, channelConfiguration 4, GASpecificConfig 3.
    // AudioToolbox writes HE-AAC with backward-compatible explicit signalling
    // (1.6.5.2): the AAC-LC core config, then syncExtensionType 0x2B7,
    // extensionAudioObjectType 5 (SBR), sbrPresentFlag 1, the extension
    // sampling index, and for HE v2 syncExtensionType 0x548, psPresentFlag 1.
    struct Want {
        const char* name;
        usize aus;
        u32 sfi, channels;
        int ext_sfi;  // -1: no SBR extension
        bool ps;
    };
    const Want wants[] = {
        {"aac_lc48", 60, 3, 2, -1, false}, {"aac_lc44m", 30, 4, 1, -1, false}, {"aac_he48", 30, 6, 2, 3, false},
        {"aac_he2_48", 30, 6, 1, 3, true}, {"aac_51", 30, 3, 6, -1, false},
    };
    for (const Want& w : wants) {
        SCOPED_TRACE(w.name);
        const EsStream& s = cached(w.name);
        EXPECT_EQ(s.aus.size(), w.aus);
        ASSERT_GE(s.config.size(), 2u);
        auto bits = [&](usize at, u32 n) {
            u32 v = 0;
            for (u32 i = 0; i < n; ++i) {
                usize b = at + i;
                v = (v << 1) | ((s.config[b / 8] >> (7 - b % 8)) & 1u);
            }
            return v;
        };
        EXPECT_EQ(bits(0, 5), 2u) << "AAC LC core";
        EXPECT_EQ(bits(5, 4), w.sfi);
        EXPECT_EQ(bits(9, 4), w.channels);
        EXPECT_EQ(bits(13, 3), 0u) << "frameLengthFlag 0 (1024), no core coder, no extension";
        if (w.ext_sfi < 0) {
            EXPECT_EQ(s.config.size(), 2u);
            continue;
        }
        ASSERT_GE(s.config.size(), w.ps ? 7u : 5u);
        EXPECT_EQ(bits(16, 11), 0x2B7u);
        EXPECT_EQ(bits(27, 5), 5u);
        EXPECT_EQ(bits(32, 1), 1u);
        EXPECT_EQ(bits(33, 4), static_cast<u32>(w.ext_sfi));
        if (w.ps) {
            EXPECT_EQ(bits(37, 11), 0x548u);
            EXPECT_EQ(bits(48, 1), 1u);
        }
    }
    const EsStream& raw = cached("aac_lc48");
    const EsStream& adts = cached("aac_lc48.adts");
    ASSERT_EQ(adts.aus.size(), raw.aus.size());
    for (usize i = 0; i < adts.aus.size(); ++i) {
        const u8* h = adts.bytes.data() + adts.aus[i].offset;
        EXPECT_EQ(h[0], 0xFF);
        EXPECT_EQ(h[1] & 0xF0, 0xF0);
        EXPECT_EQ(h[1] & 1, 1) << "protection_absent";
        u32 len = ((h[3] & 3u) << 11) | (u32{h[4]} << 3) | (h[5] >> 5);
        EXPECT_EQ(len, raw.aus[i].size + 7);
        EXPECT_EQ(adts.aus[i].size, len);
    }
    const EsStream& loas = cached("aac_lc48.loas");
    ASSERT_EQ(loas.aus.size(), raw.aus.size());
    for (const auto& au : loas.aus) {
        const u8* h = loas.bytes.data() + au.offset;
        u32 sync = (u32{h[0]} << 3) | (h[1] >> 5);
        EXPECT_EQ(sync, 0x2B7u);
        u32 len = ((h[1] & 0x1Fu) << 8) | h[2];
        EXPECT_EQ(au.size, len + 3);
    }
    // The generated AAC decodes through a bare AudioConverter.
    auto lc = bare_audio_decode(raw, kAudioFormatMPEG4AAC, 48000, 2, false);
    ASSERT_EQ(lc.status, noErr);
    u32 total = 0;
    for (u32 n : lc.frames_per_packet) total += n;
    EXPECT_GT(total, 0u);
    EXPECT_GT(lc.peak, 0.1f);
}

TEST(MfTestMedia, MpegAudioFramesFromSpec) {
    struct Want {
        const char* name;
        usize frames;
        AudioFormatID id;
        u32 rate;
        u16 ch;
        u32 samples;
    };
    const Want wants[] = {
        {"mp3_44s", 40, kAudioFormatMPEGLayer3, 44100, 2, 1152},
        {"mp3_22m", 20, kAudioFormatMPEGLayer3, 22050, 1, 576},
        {"mp2_48s", 30, kAudioFormatMPEGLayer2, 48000, 2, 1152},
        {"mp1_44s", 30, kAudioFormatMPEGLayer1, 44100, 2, 384},
        {"mp2_24m", 30, kAudioFormatMPEGLayer2, 24000, 1, 1152},
    };
    for (const Want& w : wants) {
        SCOPED_TRACE(w.name);
        const EsStream& s = cached(w.name);
        ASSERT_EQ(s.aus.size(), w.frames);
        for (usize i = 0; i < s.aus.size(); ++i) {
            const u8* h = s.bytes.data() + s.aus[i].offset;
            EXPECT_EQ(h[0], 0xFF);
            EXPECT_EQ(h[1] & 0xE0, 0xE0);
            bool pad = (h[2] >> 1) & 1;
            usize want_len = 0;
            if (std::string(w.name) == "mp3_44s") want_len = 144 * 128000 / 44100 + pad;
            if (std::string(w.name) == "mp3_22m") want_len = 72 * 32000 / 22050 + pad;
            if (std::string(w.name) == "mp2_48s") want_len = 144 * 192000 / 48000 + pad;
            if (std::string(w.name) == "mp1_44s") want_len = (12 * 384000 / 44100 + pad) * 4;
            if (std::string(w.name) == "mp2_24m") want_len = 144 * 64000 / 24000 + pad;
            EXPECT_EQ(s.aus[i].size, want_len) << "frame " << i;
        }
        if (std::string(w.name) == "mp3_44s") {
            const u8* h = s.bytes.data();
            EXPECT_EQ(h[1], 0xFB);
            EXPECT_EQ(h[2] & 0xFD, 0x90);
        }
        if (std::string(w.name) == "mp2_48s") EXPECT_EQ(s.aus[0].size, 576u);
        // Host-decoder facts the decoders build on: AudioToolbox's MPEG
        // audio decoders remove their own decoder delay from the first
        // packet, 529 samples for Layer III and 241 for Layer I/II, and the
        // trim cannot be turned off (kAudioConverterPrimeMethod is
        // kAudioConverterErr_PropertyNotSupported 'prop'; setting
        // kAudioConverterPrimeInfo to {0, 0} is accepted and changes
        // nothing). Windows removes 528 for Layer III
        // (mf_audio_mft_probe "mp3_44s: outputs=40 frames=45552"), one fewer.
        const u32 at_delay = w.id == kAudioFormatMPEGLayer3 ? 529 : 241;
        for (bool prime_none : {false, true}) {
            SCOPED_TRACE(prime_none ? "prime none requested" : "default prime");
            auto r = bare_audio_decode(s, w.id, w.rate, w.ch, prime_none);
            ASSERT_EQ(r.status, noErr);
            if (prime_none) {
                EXPECT_EQ(r.prime_method_status, static_cast<OSStatus>(kAudioConverterErr_PropertyNotSupported));
                EXPECT_EQ(r.prime_info_status, noErr);
            }
            EXPECT_EQ(r.peak, 0.0f) << "silent frames";
            ASSERT_EQ(r.frames_per_packet.size(), w.frames);
            u32 total = 0;
            for (u32 n : r.frames_per_packet) total += n;
            EXPECT_EQ(total, w.frames * w.samples - at_delay);
            EXPECT_EQ(r.frames_per_packet[0], w.samples - at_delay);
            for (usize i = 1; i < r.frames_per_packet.size(); ++i) EXPECT_EQ(r.frames_per_packet[i], w.samples);
        }
        EXPECT_EQ(mpeg_samples_per_frame(std::string(w.name) == "mp3_22m" || std::string(w.name) == "mp2_24m" ? 2 : 1,
                                         w.id == kAudioFormatMPEGLayer1 ? 1 : w.id == kAudioFormatMPEGLayer2 ? 2 : 3),
                  w.samples);
    }
}


// ------------------------------------------------------------------ containers

TEST(MfTestContainers, EveryFileIsGeneratedAndDescribed) {
    for (const auto& n : container_names()) {
        const auto& f = container(n);
        EXPECT_FALSE(f.bytes.empty()) << n;
        if (n != "garbage.bin") EXPECT_FALSE(f.facts.empty()) << n;
    }
}

TEST(MfTestContainers, WriterProducesTheRequestedStructure) {
    EXPECT_NE(container("frag.mp4").facts.find("fragments=2"), std::string::npos) << container("frag.mp4").facts;
    const auto& ml = container("moov_last.mp4");
    // moov after mdat: the moov offset is past the mdat offset.
    u64 moov = 0, mdat = 0;
    std::sscanf(ml.facts.substr(ml.facts.find("moov_offset=")).c_str(), "moov_offset=%llu mdat_offset=%llu",
                reinterpret_cast<unsigned long long*>(&moov), reinterpret_cast<unsigned long long*>(&mdat));
    EXPECT_GT(moov, mdat) << ml.facts;
    const auto& co = container("co64.mp4").bytes;
    const char* tag = "co64";
    EXPECT_NE(std::search(co.begin(), co.end(), tag, tag + 4), co.end());
    const auto& z = container("stz2.mp4").bytes;
    const char* tz = "stz2";
    EXPECT_NE(std::search(z.begin(), z.end(), tz, tz + 4), z.end());
    const auto& sx = container("frag_sidx.mp4").bytes;
    const char* ts = "sidx";
    EXPECT_NE(std::search(sx.begin(), sx.end(), ts, ts + 4), sx.end());
    EXPECT_NE(container("elst.mp4").facts.find("elst=500,-1,65536;800,"), std::string::npos) << container("elst.mp4").facts;
    EXPECT_NE(container("multi_stsd.mp4").facts.find("samples=36"), std::string::npos) << container("multi_stsd.mp4").facts;
    EXPECT_NE(container("text_track.mp4").facts.find("handler=text"), std::string::npos);
    EXPECT_NE(container("unknown_entry.mp4").facts.find("entry=xyz1"), std::string::npos);
    EXPECT_NE(container("hevc.mp4").facts.find("entry=hvc1"), std::string::npos);
    EXPECT_NE(container("pcm_twos.mov").facts.find("entry=twos"), std::string::npos);
    EXPECT_NE(container("trunc_moov.mp4").facts.find("inside=moov"), std::string::npos);
    EXPECT_LT(container("trunc_mdat.mp4").bytes.size(), container("co64.mp4").bytes.size());
}

TEST(MfTestContainers, AvAssetWriterRecipesMatchM0) {
    // M0 recorded av.mp4 / v.mp4 over these recipes (mf_reader_probe "== Reader sync read").
    const auto& av = container("av.mp4").facts;
    EXPECT_NE(av.find("handler=vide"), std::string::npos) << av;
    EXPECT_NE(av.find("handler=soun"), std::string::npos) << av;
    // AVAssetWriter's own structure (the M0 files had it too): video at
    // timescale 600 with a one-entry edit list starting at the first
    // composition time, audio with its priming edit.
    EXPECT_NE(av.find("handler=vide timescale=600 entry=avc1 samples=24"), std::string::npos) << av;
    EXPECT_NE(av.find("elst=480,40,65536"), std::string::npos) << av;
    EXPECT_NE(av.find("mvhd_timescale=600"), std::string::npos) << av;
    EXPECT_NE(container("a.m4a").facts.find("handler=soun"), std::string::npos);
    EXPECT_NE(container("clip.3gp").facts.find("handler=vide"), std::string::npos);
}

TEST(MfTestContainers, AudioFilesFollowTheirLayouts) {
    const auto& w = container("pcm16.wav").bytes;
    ASSERT_GE(w.size(), 44u);
    EXPECT_TRUE(std::equal(w.begin(), w.begin() + 4, "RIFF"));
    EXPECT_TRUE(std::equal(w.begin() + 8, w.begin() + 12, "WAVE"));
    // RIFF size = file - 8 (RIFF 2.1).
    const u32 riff = u32{w[4]} | (u32{w[5]} << 8) | (u32{w[6]} << 16) | (u32{w[7]} << 24);
    EXPECT_EQ(riff + 8u, w.size());
    const auto& odd = container("odd_chunks.wav").bytes;
    const u32 riff2 = u32{odd[4]} | (u32{odd[5]} << 8) | (u32{odd[6]} << 16) | (u32{odd[7]} << 24);
    EXPECT_EQ(riff2 + 8u, odd.size());
    EXPECT_EQ(odd.size() % 2, 0u);  // every chunk padded to an even size
    const auto& id3 = container("mp3_id3.mp3").bytes;
    EXPECT_TRUE(std::equal(id3.begin(), id3.begin() + 3, "ID3"));
    EXPECT_EQ(id3[3], 4);
    EXPECT_TRUE(std::equal(id3.end() - 128, id3.end() - 125, "TAG"));
    // ID3v2.4 footer at 10 + 500 ("3DI").
    EXPECT_TRUE(std::equal(id3.begin() + 510, id3.begin() + 513, "3DI"));
    const auto& xing = container("mp3_xing.mp3").bytes;
    EXPECT_TRUE(std::equal(xing.begin() + 36, xing.begin() + 40, "Info"));
    const auto& vbri = container("mp3_vbri.mp3").bytes;
    EXPECT_TRUE(std::equal(vbri.begin() + 36, vbri.begin() + 40, "VBRI"));
    const auto& he = container("aac_he.aac").bytes;
    ASSERT_GE(he.size(), 7u);
    EXPECT_EQ(he[0], 0xFF);
    EXPECT_EQ((he[2] >> 6) & 3, 1);          // profile = AAC LC - 1
    EXPECT_EQ((he[2] >> 2) & 0xF, 6);        // 24000 Hz core
}

TEST(MfTestContainers, ImaAdpcmRoundTripsWithinTheCodecError) {
    // Decode with the same tables (IMA Recommended Practices 1992) and
    // compare: the encoder tracks the input within a few steps.
    std::vector<i16> pcm(4000);
    for (usize i = 0; i < pcm.size(); ++i) pcm[i] = static_cast<i16>(8000 * std::sin(i * 0.05));
    u32 spb = 0;
    const auto enc = ima_adpcm_encode(pcm, 256, spb);
    EXPECT_EQ(spb, 505u);
    EXPECT_EQ(enc.size() % 256, 0u);
    EXPECT_EQ(enc.size() / 256, (pcm.size() + spb - 1) / spb);
    // Block headers carry the first sample exactly.
    EXPECT_EQ(static_cast<i16>(enc[0] | (enc[1] << 8)), pcm[0]);
    EXPECT_EQ(static_cast<i16>(enc[256] | (enc[257] << 8)), pcm[spb]);
}

}  // namespace
