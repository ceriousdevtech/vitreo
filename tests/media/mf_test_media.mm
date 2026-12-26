// SPDX-License-Identifier: LGPL-2.1-only
//
// In-tree test media (see mf_test_media.hpp). Video and AAC encoding follow
// the M0 generator (tools/oracle_probe/mf_m0_media_gen.m, Vitreo's own code)
// with identical encoder parameters, so the M0 recordings describe the same
// picture structure; MPEG audio comes from mpeg_audio_frames.cpp.

#import <AudioToolbox/AudioToolbox.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include "mf_test_media.hpp"
#include "mpeg_audio_frames.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>

namespace vitreo::mediatest {

namespace {

[[noreturn]] void die(const std::string& what, OSStatus st) {
    std::fprintf(stderr, "mf_test_media: %s (%d)\n", what.c_str(), static_cast<int>(st));
    std::abort();
}

constexpr i64 kFrameHns = 333333;

i64 frame_hns(CMTime t) {
    double frames = CMTimeGetSeconds(t) * 30.0;
    return static_cast<i64>(std::llround(frames)) * kFrameHns;
}

int luma_value(u32 index, u32 x, u32 r, int variant) {
    if (r < 16) {
        if (x >= 16 && x < 144) {
            u32 bit = (x - 16) / 16;
            return ((index >> bit) & 1) ? 235 : 16;
        }
        return 16;
    }
    // moving gradient, kept in 48..200 so it never reads as a bar
    return 48 + static_cast<int>((x * 3 + r * 2 + index * 5 + static_cast<u32>(variant) * 37) % 152);
}

void fill_frame(CVPixelBufferRef pb, u32 index, bool ten_bit, int variant) {
    CVPixelBufferLockBaseAddress(pb, 0);
    size_t w = CVPixelBufferGetWidthOfPlane(pb, 0), h = CVPixelBufferGetHeightOfPlane(pb, 0);
    auto* y = static_cast<u8*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    auto* c = static_cast<u8*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    size_t cs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    size_t cw = CVPixelBufferGetWidthOfPlane(pb, 1), ch = CVPixelBufferGetHeightOfPlane(pb, 1);
    for (size_t r = 0; r < h; ++r) {
        for (size_t x = 0; x < w; ++x) {
            int v = luma_value(index, static_cast<u32>(x), static_cast<u32>(r), variant);
            if (ten_bit) reinterpret_cast<u16*>(y + r * ys)[x] = static_cast<u16>((v * 4) << 6);
            else y[r * ys + x] = static_cast<u8>(v);
        }
    }
    for (size_t r = 0; r < ch; ++r) {
        for (size_t x = 0; x < cw; ++x) {
            int u = 128, v = 128;
            if (r >= 8) {
                u = 96 + static_cast<int>((x + index + static_cast<u32>(variant) * 11) % 64);
                v = 96 + static_cast<int>((r * 2 + static_cast<u32>(variant) * 7) % 64);
            }
            if (ten_bit) {
                reinterpret_cast<u16*>(c + r * cs)[2 * x] = static_cast<u16>((u * 4) << 6);
                reinterpret_cast<u16*>(c + r * cs)[2 * x + 1] = static_cast<u16>((v * 4) << 6);
            } else {
                c[r * cs + 2 * x] = static_cast<u8>(u);
                c[r * cs + 2 * x + 1] = static_cast<u8>(v);
            }
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
}

bool is_key(CMSampleBufferRef sb) {
    CFArrayRef a = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    if (!a || CFArrayGetCount(a) == 0) return true;
    auto d = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(a, 0));
    auto ns = static_cast<CFBooleanRef>(CFDictionaryGetValue(d, kCMSampleAttachmentKey_NotSync));
    return !(ns && CFBooleanGetValue(ns));
}

std::vector<std::vector<u8>> parameter_sets(CMFormatDescriptionRef f, bool hevc) {
    std::vector<std::vector<u8>> sets;
    size_t count = 0;
    int nal_len = 0;
    if (!hevc) CMVideoFormatDescriptionGetH264ParameterSetAtIndex(f, 0, nullptr, nullptr, &count, &nal_len);
    else CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(f, 0, nullptr, nullptr, &count, &nal_len);
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* p = nullptr;
        size_t n = 0;
        if (!hevc) CMVideoFormatDescriptionGetH264ParameterSetAtIndex(f, i, &p, &n, nullptr, nullptr);
        else CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(f, i, &p, &n, nullptr, nullptr);
        sets.emplace_back(p, p + n);
    }
    return sets;
}

constexpr u8 kStartCode[4] = {0, 0, 0, 1};

void append(std::vector<u8>& v, const u8* p, usize n) { v.insert(v.end(), p, p + n); }

// Annex B: each 4-byte AVCC length becomes a start code; parameter sets go
// in band before every key frame.
void append_annexb(EsStream& es, CMSampleBufferRef sb, bool hevc) {
    AccessUnit au;
    au.offset = es.bytes.size();
    au.key = is_key(sb);
    if (au.key) {
        for (const auto& ps : parameter_sets(CMSampleBufferGetFormatDescription(sb), hevc)) {
            append(es.bytes, kStartCode, 4);
            append(es.bytes, ps.data(), ps.size());
        }
    }
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
    size_t len = CMBlockBufferGetDataLength(bb);
    std::vector<u8> raw(len);
    CMBlockBufferCopyDataBytes(bb, 0, len, raw.data());
    size_t o = 0;
    while (o + 4 <= len) {
        u32 n = (u32{raw[o]} << 24) | (u32{raw[o + 1]} << 16) | (u32{raw[o + 2]} << 8) | raw[o + 3];
        o += 4;
        if (o + n > len) die("AVCC length", -1);
        append(es.bytes, kStartCode, 4);
        append(es.bytes, raw.data() + o, n);
        o += n;
    }
    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
    CMTime dts = CMSampleBufferGetDecodeTimeStamp(sb);
    if (!CMTIME_IS_VALID(dts)) dts = pts;
    au.size = es.bytes.size() - au.offset;
    au.pts = frame_hns(pts);
    au.dts = frame_hns(dts);
    es.aus.push_back(au);
}

// ------------------------------------------------------------------ audio

struct PcmSource {
    double rate;
    int channels;
    long long frame;
    bool per_channel;
    int variant;
    std::vector<float> buf;
    size_t buf_frames;
};

OSStatus pcm_input(AudioConverterRef, UInt32* n, AudioBufferList* io, AudioStreamPacketDescription** d, void* user) {
    auto* s = static_cast<PcmSource*>(user);
    UInt32 frames = *n;
    if (frames > s->buf_frames) frames = static_cast<UInt32>(s->buf_frames);
    for (UInt32 i = 0; i < frames; ++i) {
        double t = static_cast<double>(s->frame + i) / s->rate;
        for (int ch = 0; ch < s->channels; ++ch) {
            double hz = s->per_channel ? 300.0 * (ch + 1) : 1000.0;
            s->buf[i * s->channels + ch] = static_cast<float>(0.25 * std::sin(2.0 * M_PI * hz * t + s->variant * 0.7));
        }
    }
    s->frame += frames;
    io->mNumberBuffers = 1;
    io->mBuffers[0].mData = s->buf.data();
    io->mBuffers[0].mNumberChannels = static_cast<UInt32>(s->channels);
    io->mBuffers[0].mDataByteSize = frames * static_cast<UInt32>(s->channels) * sizeof(float);
    *n = frames;
    if (d) *d = nullptr;
    return noErr;
}

size_t read_descr_len(const u8* p, size_t n, size_t& o) {
    size_t len = 0;
    for (int k = 0; k < 4 && o < n; ++k) {
        u8 b = p[o++];
        len = (len << 7) | (b & 0x7f);
        if (!(b & 0x80)) break;
    }
    return len;
}

// DecoderSpecificInfo (tag 0x05) inside the encoder's ES_Descriptor cookie
// (ISO/IEC 14496-1 7.2.6.5 - 7.2.6.7).
std::vector<u8> find_dsi(const u8* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (p[i] != 0x03) continue;
        size_t o = i + 1;
        read_descr_len(p, n, o);
        o += 3;  // ES_ID(16) + flags(8); the encoder writes no dependsOn/URL/OCR
        if (o >= n || p[o] != 0x04) continue;
        o += 1;
        read_descr_len(p, n, o);
        o += 13;  // objectTypeIndication .. avgBitrate
        if (o >= n || p[o] != 0x05) continue;
        o += 1;
        size_t slen = read_descr_len(p, n, o);
        if (o + slen <= n) return {p + o, p + o + slen};
    }
    return {};
}

class BitWriter {
public:
    void put(u32 v, u32 n) {
        for (u32 i = n; i-- > 0;) {
            if (m_bit % 8 == 0) m_out.push_back(0);
            if ((v >> i) & 1) m_out.back() |= static_cast<u8>(0x80 >> (m_bit % 8));
            ++m_bit;
        }
    }
    void align() { m_bit = (m_bit + 7) & ~usize{7}; }
    std::vector<u8>& bytes() { return m_out; }

private:
    std::vector<u8> m_out;
    usize m_bit{0};
};

// ------------------------------------------------------------------ SPS geometry

struct Bits {
    const u8* p;
    size_t n, bit;
    bool bad;
};
u32 rd_u(Bits& b, int k) {
    u32 v = 0;
    for (int i = 0; i < k; ++i) {
        if (b.bit >= b.n * 8) {
            b.bad = true;
            return 0;
        }
        v = (v << 1) | ((b.p[b.bit >> 3] >> (7 - (b.bit & 7))) & 1);
        b.bit++;
    }
    return v;
}
u32 rd_ue(Bits& b) {
    int zeros = 0;
    while (!b.bad && rd_u(b, 1) == 0) {
        if (++zeros > 31) {
            b.bad = true;
            return 0;
        }
    }
    return zeros ? ((1u << zeros) - 1 + rd_u(b, zeros)) : 0;
}
i32 rd_se(Bits& b) {
    u32 k = rd_ue(b);
    return (k & 1) ? static_cast<i32>((k + 1) / 2) : -static_cast<i32>(k / 2);
}
std::vector<u8> rbsp(const u8* b, size_t n) {
    std::vector<u8> out;
    int zeros = 0;
    for (size_t i = 0; i < n; ++i) {
        if (zeros >= 2 && b[i] == 3) {
            zeros = 0;
            continue;
        }
        out.push_back(b[i]);
        zeros = b[i] == 0 ? zeros + 1 : 0;
    }
    return out;
}
void skip_scaling_list(Bits& b, int size) {
    int last = 8, next = 8;
    for (int j = 0; j < size; ++j) {
        if (next != 0) next = (last + rd_se(b) + 256) % 256;
        last = next == 0 ? last : next;
    }
}
std::string h264_geometry(const u8* nal, size_t n) {
    auto r = rbsp(nal, n);
    Bits b{r.data(), r.size(), 8, false};
    u32 profile = rd_u(b, 8);
    rd_u(b, 16);
    rd_ue(b);
    u32 chroma = 1;
    static const u32 high[] = {100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135};
    bool is_high = false;
    for (u32 h : high) is_high |= profile == h;
    if (is_high) {
        chroma = rd_ue(b);
        if (chroma == 3) rd_u(b, 1);
        rd_ue(b);
        rd_ue(b);
        rd_u(b, 1);
        if (rd_u(b, 1)) {
            for (int i = 0; i < (chroma != 3 ? 8 : 12); ++i)
                if (rd_u(b, 1)) skip_scaling_list(b, i < 6 ? 16 : 64);
        }
    }
    rd_ue(b);
    u32 poc = rd_ue(b);
    if (poc == 0) rd_ue(b);
    else if (poc == 1) {
        rd_u(b, 1);
        rd_se(b);
        rd_se(b);
        u32 k = rd_ue(b);
        for (u32 i = 0; i < k && !b.bad; ++i) rd_se(b);
    }
    rd_ue(b);
    rd_u(b, 1);
    u32 wmbs = rd_ue(b) + 1, hmap = rd_ue(b) + 1;
    u32 frame_mbs_only = rd_u(b, 1);
    if (!frame_mbs_only) rd_u(b, 1);
    rd_u(b, 1);
    u32 l = 0, rr = 0, t = 0, bt = 0;
    if (rd_u(b, 1)) {
        l = rd_ue(b);
        rr = rd_ue(b);
        t = rd_ue(b);
        bt = rd_ue(b);
    }
    if (b.bad) return {};
    char s[128];
    std::snprintf(s, sizeof s, "%ux%u MBs frame_mbs_only=%u crop=%u,%u,%u,%u", wmbs, hmap * (2 - frame_mbs_only),
                  frame_mbs_only, l, rr, t, bt);
    return s;
}
std::string hevc_geometry(const u8* nal, size_t n) {
    auto r = rbsp(nal, n);
    Bits b{r.data(), r.size(), 16, false};
    rd_u(b, 4);
    u32 subs = rd_u(b, 3);
    rd_u(b, 1);
    rd_u(b, 32);
    rd_u(b, 32);
    rd_u(b, 32);
    u32 prof_present[8] = {0}, lvl_present[8] = {0};
    for (u32 i = 0; i < subs; ++i) {
        prof_present[i] = rd_u(b, 1);
        lvl_present[i] = rd_u(b, 1);
    }
    if (subs > 0)
        for (u32 i = subs; i < 8; ++i) rd_u(b, 2);
    for (u32 i = 0; i < subs; ++i) {
        if (prof_present[i]) {
            rd_u(b, 32);
            rd_u(b, 32);
            rd_u(b, 24);
        }
        if (lvl_present[i]) rd_u(b, 8);
    }
    rd_ue(b);
    u32 chroma = rd_ue(b);
    if (chroma == 3) rd_u(b, 1);
    u32 w = rd_ue(b), h = rd_ue(b);
    u32 l = 0, rr = 0, t = 0, bt = 0;
    if (rd_u(b, 1)) {
        l = rd_ue(b);
        rr = rd_ue(b);
        t = rd_ue(b);
        bt = rd_ue(b);
    }
    if (b.bad) return {};
    char s[128];
    std::snprintf(s, sizeof s, "%ux%u conf=%u,%u,%u,%u", w, h, l, rr, t, bt);
    return s;
}

struct Nal {
    const u8* p;
    size_t n;
};
std::vector<Nal> nals_of(const u8* p, size_t n) {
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

}  // namespace

// ------------------------------------------------------------------ specs

const std::vector<VideoSpec>& video_specs() {
    static const std::vector<VideoSpec> k = {
        {"h264_a", TestCodec::H264, 176, 144, 24, true, false, false, "0 4 2 1 3 8 6 5 7 10 9 11 12 14 13 16 15 18 17 20 19 22 21 23"},
        {"h264_b", TestCodec::H264, 320, 240, 12, true, false, false, "0 4 2 1 3 8 6 5 7 10 9 11"},
        {"h264_1080", TestCodec::H264, 1920, 1080, 4, false, false, false, "0 1 2 3"},
        {"h264_vui", TestCodec::H264, 176, 144, 6, true, true, false, "0 4 2 1 3 5"},
        {"hevc_a", TestCodec::Hevc, 176, 144, 24, true, false, false, "0 4 2 1 3 8 6 5 7 12 10 9 11 16 14 13 15 20 18 17 19 23 22 21"},
        {"hevc_b", TestCodec::Hevc, 320, 240, 12, true, false, false, "0 4 2 1 3 8 6 5 7 11 10 9"},
        {"hevc_1080", TestCodec::Hevc, 1920, 1080, 4, false, false, false, "0 1 2 3"},
        {"hevc_main10", TestCodec::Hevc, 176, 144, 12, true, false, true, "0 4 2 1 3 8 6 5 7 11 10 9"},
        // D3D-mode recordings (mf_m7_d3d_probe "== M7 D3D video more":
        // texture-array size and hold runs at 720p / 1080p), generated only
        // when named (vitreo_mf_test_media_dump --m7).
        {"h264_m7_720", TestCodec::H264, 1280, 720, 30, true, false, false,
         "0 4 2 1 3 8 6 5 7 10 9 11 12 14 13 16 15 18 17 20 19 22 21 23 24 26 25 28 27 29"},
        {"h264_m7_1080", TestCodec::H264, 1920, 1080, 30, true, false, false,
         "0 4 2 1 3 8 6 5 7 10 9 11 12 14 13 16 15 18 17 20 19 22 21 23 24 26 25 28 27 29"},
        {"hevc_m7_720", TestCodec::Hevc, 1280, 720, 30, true, false, false,
         "0 4 2 1 3 8 6 5 7 12 10 9 11 16 14 13 15 20 18 17 19 24 22 21 23 28 26 25 27 29"},
        // Benchmark streams, generated only when named.
        {"h264_bench_1080p60", TestCodec::H264, 1920, 1080, 300, true, false, false},
        {"h264_bench_2160p30", TestCodec::H264, 3840, 2160, 300, true, false, false},
        {"hevc_bench_1080p60", TestCodec::Hevc, 1920, 1080, 300, true, false, false},
        {"hevc10_bench_1080p60", TestCodec::Hevc, 1920, 1080, 300, true, false, true},
    };
    return k;
}

const std::vector<AudioSpec>& audio_specs() {
    static const std::vector<AudioSpec> k = {
        {"aac_lc48", kAudioFormatMPEG4AAC, 48000, 2, 60, false},
        {"aac_lc44m", kAudioFormatMPEG4AAC, 44100, 1, 30, false},
        {"aac_he48", kAudioFormatMPEG4AAC_HE, 48000, 2, 30, false},
        {"aac_he2_48", kAudioFormatMPEG4AAC_HE_V2, 48000, 2, 30, false},
        {"aac_51", kAudioFormatMPEG4AAC, 48000, 6, 30, true},
    };
    return k;
}

const VideoSpec* find_video_spec(const std::string& name) {
    for (const auto& s : video_specs())
        if (name == s.name) return &s;
    return nullptr;
}

// ------------------------------------------------------------------ video

namespace {

EsStream encode_video(const VideoSpec& s, int variant) {
    @autoreleasepool {
        const bool hevc = s.codec == TestCodec::Hevc;
        NSMutableArray* samples = [NSMutableArray array];
        VTCompressionSessionRef vt = nullptr;
        NSDictionary* spec = @{(id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder : @YES};
        OSStatus st = VTCompressionSessionCreate(nullptr, static_cast<int32_t>(s.width), static_cast<int32_t>(s.height),
                                                 hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264,
                                                 (__bridge CFDictionaryRef)spec, nullptr, nullptr, nullptr, nullptr, &vt);
        if (st) die(std::string("VTCompressionSessionCreate ") + s.name, st);
        CFStringRef profile = !hevc     ? kVTProfileLevel_H264_High_AutoLevel
                              : s.main10 ? kVTProfileLevel_HEVC_Main10_AutoLevel
                                         : kVTProfileLevel_HEVC_Main_AutoLevel;
        VTSessionSetProperty(vt, kVTCompressionPropertyKey_ProfileLevel, profile);
        VTSessionSetProperty(vt, kVTCompressionPropertyKey_RealTime, kCFBooleanFalse);
        VTSessionSetProperty(vt, kVTCompressionPropertyKey_AllowFrameReordering, s.reorder ? kCFBooleanTrue : kCFBooleanFalse);
        // Key frames come only from ForceKeyFrame every 12 frames.
        VTSessionSetProperty(vt, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef) @1000);
        VTSessionSetProperty(vt, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef) @30);
        // 0.85 keeps H.264 High (profile 100); 1.0 switches to High 4:4:4
        // Predictive, which Windows' decoder does not support.
        VTSessionSetProperty(vt, kVTCompressionPropertyKey_Quality, (__bridge CFTypeRef) @0.85);
        if (s.vui) {
            VTSessionSetProperty(vt, kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_709_2);
            VTSessionSetProperty(vt, kVTCompressionPropertyKey_TransferFunction, kCVImageBufferTransferFunction_ITU_R_709_2);
            VTSessionSetProperty(vt, kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2);
        }
        OSType fmt = s.main10 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                     : s.vui  ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                              : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        NSDictionary* attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey : @{}};
        __block OSStatus cb_status = noErr;
        for (u32 i = 0; i < s.frames; ++i) {
            CVPixelBufferRef pb = nullptr;
            st = CVPixelBufferCreate(nullptr, s.width, s.height, fmt, (__bridge CFDictionaryRef)attrs, &pb);
            if (st) die("CVPixelBufferCreate", st);
            fill_frame(pb, i, s.main10, variant);
            if (s.vui) {
                CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
                CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
                CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
            }
            NSDictionary* opts = (i % 12 == 0) ? @{(id)kVTEncodeFrameOptionKey_ForceKeyFrame : @YES} : nil;
            st = VTCompressionSessionEncodeFrameWithOutputHandler(
                vt, pb, CMTimeMake(i, 30), CMTimeMake(1, 30), (__bridge CFDictionaryRef)opts, nullptr,
                ^(OSStatus status, VTEncodeInfoFlags, CMSampleBufferRef sb) {
                  @synchronized(samples) {
                      if (status || !sb) cb_status = status ? status : -1;
                      else [samples addObject:(__bridge id)sb];
                  }
                });
            CVPixelBufferRelease(pb);
            if (st) die("VTCompressionSessionEncodeFrame", st);
        }
        VTCompressionSessionCompleteFrames(vt, kCMTimeInvalid);
        VTCompressionSessionInvalidate(vt);
        CFRelease(vt);
        if (cb_status) die(std::string("encode output ") + s.name, cb_status);
        if (samples.count != s.frames) die(std::string(s.name) + " frame count", -1);
        EsStream es;
        es.name = s.name;
        for (id sb in samples) append_annexb(es, (__bridge CMSampleBufferRef)sb, hevc);
        if (samples.count) {
            CMFormatDescriptionRef f = CMSampleBufferGetFormatDescription((__bridge CMSampleBufferRef)samples[0]);
            if (f) es.platform_format = std::shared_ptr<const void>(CFRetain(f), [](const void* p) { CFRelease(p); });
        }
        return es;
    }
}

}  // namespace

EsStream make_video(const VideoSpec& s, int variant) {
    // Variant 0 is the media the M3 probe recorded over: same GOP structure.
    constexpr int kAttempts = 12;
    std::string last;
    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        EsStream es = encode_video(s, variant);
        if (!s.gop || variant != 0) return es;
        last = decode_order(es, true);
        if (last == s.gop) return es;
    }
    die(std::string(s.name) + ": VideoToolbox gave decode order '" + last + "' in " + std::to_string(kAttempts) +
            " encodes, not the recorded '" + s.gop + "' (re-record mf_m3_decoder_probe over new media)",
        -1);
}

EsStream concat_streams(const EsStream& a, const EsStream& b, i64 pts_offset, std::string name) {
    EsStream out;
    out.name = std::move(name);
    out.bytes = a.bytes;
    out.aus = a.aus;
    out.config = a.config;
    for (AccessUnit au : b.aus) {
        au.offset += a.bytes.size();
        au.pts += pts_offset;
        au.dts += pts_offset;
        out.aus.push_back(au);
    }
    out.bytes.insert(out.bytes.end(), b.bytes.begin(), b.bytes.end());
    return out;
}

// ------------------------------------------------------------------ AAC

EsStream make_aac(const AudioSpec& s, int variant) {
    AudioStreamBasicDescription in{}, enc{};
    in.mSampleRate = s.rate;
    in.mFormatID = kAudioFormatLinearPCM;
    in.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    in.mChannelsPerFrame = s.channels;
    in.mBitsPerChannel = 32;
    in.mBytesPerFrame = in.mBytesPerPacket = 4u * s.channels;
    in.mFramesPerPacket = 1;
    enc.mSampleRate = s.rate;
    enc.mFormatID = s.format;
    enc.mChannelsPerFrame = s.channels;
    UInt32 sz = sizeof enc;
    AudioFormatGetProperty(kAudioFormatProperty_FormatInfo, 0, nullptr, &sz, &enc);
    AudioConverterRef conv = nullptr;
    OSStatus st = AudioConverterNew(&in, &enc, &conv);
    if (st) die(std::string("AudioConverterNew ") + s.name, st);
    if (s.channels == 6) {
        // Input channel k is in MPEG 5.1 A order (L R C LFE Ls Rs, the WAVE
        // order); the encoder maps it to the AAC 5.1 order (C L R Ls Rs LFE).
        AudioChannelLayout il{};
        il.mChannelLayoutTag = kAudioChannelLayoutTag_MPEG_5_1_A;
        st = AudioConverterSetProperty(conv, kAudioConverterInputChannelLayout, sizeof il, &il);
        if (st) die("kAudioConverterInputChannelLayout", st);
        AudioChannelLayout ol{};
        ol.mChannelLayoutTag = kAudioChannelLayoutTag_AAC_5_1;
        st = AudioConverterSetProperty(conv, kAudioConverterOutputChannelLayout, sizeof ol, &ol);
        if (st) die("kAudioConverterOutputChannelLayout", st);
    }
    sz = sizeof enc;
    AudioConverterGetProperty(conv, kAudioConverterCurrentOutputStreamDescription, &sz, &enc);
    UInt32 maxp = 0;
    sz = sizeof maxp;
    AudioConverterGetProperty(conv, kAudioConverterPropertyMaximumOutputPacketSize, &sz, &maxp);
    PcmSource src{static_cast<double>(s.rate), s.channels, 0, s.per_channel_tones, variant, {}, 4096};
    src.buf.assign(src.buf_frames * s.channels, 0.0f);
    std::vector<u8> pkt(maxp);
    std::vector<std::vector<u8>> packets;
    while (packets.size() < s.aus) {
        AudioBufferList bl{1, {{static_cast<UInt32>(s.channels), maxp, pkt.data()}}};
        AudioStreamPacketDescription d{};
        UInt32 n = 1;
        st = AudioConverterFillComplexBuffer(conv, pcm_input, &src, &n, &bl, &d);
        if (st) die("AudioConverterFillComplexBuffer", st);
        if (n == 0) continue;
        packets.emplace_back(pkt.data() + d.mStartOffset, pkt.data() + d.mStartOffset + d.mDataByteSize);
    }
    EsStream out;
    out.name = s.name;
    UInt32 csz = 0;
    if (!AudioConverterGetPropertyInfo(conv, kAudioConverterCompressionMagicCookie, &csz, nullptr) && csz) {
        std::vector<u8> c(csz);
        AudioConverterGetProperty(conv, kAudioConverterCompressionMagicCookie, &csz, c.data());
        out.config = find_dsi(c.data(), csz);
        out.cookie = c;
        CMAudioFormatDescriptionRef afmt = nullptr;
        AudioChannelLayout layout{};
        layout.mChannelLayoutTag = s.channels == 1   ? kAudioChannelLayoutTag_Mono
                                   : s.channels == 2 ? kAudioChannelLayoutTag_Stereo
                                                     : kAudioChannelLayoutTag_AAC_5_1;
        if (!CMAudioFormatDescriptionCreate(nullptr, &enc, sizeof layout, &layout, c.size(), c.data(), nullptr, &afmt))
            out.platform_format = std::shared_ptr<const void>(afmt, [](const void* p) { CFRelease(p); });
    }
    AudioConverterDispose(conv);
    if (out.config.empty()) die(std::string(s.name) + ": no AudioSpecificConfig in cookie", -1);
    UInt32 fpp = enc.mFramesPerPacket ? enc.mFramesPerPacket : 1024;
    out.frames_per_packet = fpp;
    for (usize i = 0; i < packets.size(); ++i) {
        AccessUnit au;
        au.offset = out.bytes.size();
        au.size = packets[i].size();
        au.pts = au.dts = static_cast<i64>(i * fpp * 10'000'000ull / s.rate);
        au.key = true;
        out.aus.push_back(au);
        append(out.bytes, packets[i].data(), packets[i].size());
    }
    return out;
}

EsStream to_adts(const EsStream& raw) {
    // ADTS fixed + variable header (ISO/IEC 13818-7 6.2.1), no CRC. The
    // profile / sampling index / channel configuration come from the ASC.
    if (raw.config.size() < 2) die(raw.name + ": to_adts needs an AudioSpecificConfig", -1);
    const int object_type = raw.config[0] >> 3;
    const int sfi = ((raw.config[0] & 7) << 1) | (raw.config[1] >> 7);
    const int channels = (raw.config[1] >> 3) & 0xF;
    if (object_type < 1 || object_type > 4 || sfi > 12) die(raw.name + ": not expressible in ADTS", -1);
    EsStream out;
    out.name = raw.name + ".adts";
    for (const AccessUnit& in : raw.aus) {
        const usize len = in.size + 7;
        if (len > 0x1FFF) die("ADTS frame too long", -1);
        const int profile = object_type - 1;
        u8 h[7];
        h[0] = 0xFF;
        h[1] = 0xF1;  // sync, ID 0 (MPEG-4), layer 00, protection_absent 1
        h[2] = static_cast<u8>((profile << 6) | (sfi << 2) | ((channels >> 2) & 1));
        h[3] = static_cast<u8>(((channels & 3) << 6) | ((len >> 11) & 3));
        h[4] = static_cast<u8>((len >> 3) & 0xFF);
        h[5] = static_cast<u8>(((len & 7) << 5) | 0x1F);
        h[6] = 0xFC;  // buffer fullness 0x7FF (VBR), one raw data block
        AccessUnit au = in;
        au.offset = out.bytes.size();
        au.size = len;
        append(out.bytes, h, 7);
        append(out.bytes, raw.bytes.data() + in.offset, in.size);
        out.aus.push_back(au);
    }
    return out;
}

EsStream to_loas(const EsStream& raw) {
    // AudioSyncStream (14496-3 1.7.3 Table 1.42): syncword 0x2B7,
    // audioMuxLengthBytes, AudioMuxElement(muxConfigPresent = 1) with
    // useSameStreamMux 0 and StreamMuxConfig version 0 (Table 1.43): one
    // program, one layer, frameLengthType 0. The version-0 ASC is written in
    // place, so it must be exactly its byte length in bits (AAC-LC's 16-bit
    // config is).
    const int object_type = raw.config.empty() ? 0 : raw.config[0] >> 3;
    if (raw.config.size() != 2 || object_type != 2) die(raw.name + ": to_loas supports 2-byte AAC-LC configs", -1);
    EsStream out;
    out.name = raw.name + ".loas";
    out.config = raw.config;
    for (const AccessUnit& in : raw.aus) {
        BitWriter w;
        w.put(0, 1);  // useSameStreamMux
        w.put(0, 1);  // audioMuxVersion
        w.put(1, 1);  // allStreamsSameTimeFraming
        w.put(0, 6);  // numSubFrames
        w.put(0, 4);  // numProgram
        w.put(0, 3);  // numLayer
        for (u8 b : raw.config) w.put(b, 8);
        w.put(0, 3);     // frameLengthType
        w.put(0xFF, 8);  // latmBufferFullness
        w.put(0, 1);     // otherDataPresent
        w.put(0, 1);     // crcCheckPresent
        usize left = in.size;  // PayloadLengthInfo: MuxSlotLengthBytes
        while (left >= 255) {
            w.put(255, 8);
            left -= 255;
        }
        w.put(static_cast<u32>(left), 8);
        for (usize i = 0; i < in.size; ++i) w.put(raw.bytes[in.offset + i], 8);
        w.align();
        auto& ame = w.bytes();
        if (ame.size() > 0x1FFF) die("LOAS element too long", -1);
        AccessUnit au = in;
        au.offset = out.bytes.size();
        au.size = 3 + ame.size();
        const u32 hdr = (0x2B7u << 13) | static_cast<u32>(ame.size());
        out.bytes.push_back(static_cast<u8>(hdr >> 16));
        out.bytes.push_back(static_cast<u8>(hdr >> 8));
        out.bytes.push_back(static_cast<u8>(hdr));
        append(out.bytes, ame.data(), ame.size());
        out.aus.push_back(au);
    }
    return out;
}

EsStream make_mpeg_audio(const std::string& name) {
    for (const auto& s : mpeg_audio_specs())
        if (name == s.name) return write_mpeg_audio(s);
    die("unknown MPEG audio stream " + name, -1);
}

EsStream make_garbage(int variant) {
    EsStream g;
    g.name = "garbage";
    g.bytes.resize(4096);
    u32 x = 0x1234567u + static_cast<u32>(variant);
    for (auto& b : g.bytes) {
        x = x * 1664525u + 1013904223u;
        b = static_cast<u8>(x >> 24);
    }
    g.aus.push_back({0, g.bytes.size(), 0, 0, false});
    return g;
}

// ------------------------------------------------------------------ readers

u8 source_luma(const VideoSpec&, u32 frame, u32 x, u32 y, int variant) {
    return static_cast<u8>(luma_value(frame, x, y, variant));
}

int read_barcode(const u8* y, i64 pitch, u32 width, bool p010) {
    if (width < 144) return -1;
    int v = 0;
    for (int i = 0; i < 8; ++i) {
        unsigned sum = 0;
        for (int r = 4; r < 12; ++r)
            for (int c = 0; c < 8; ++c) {
                size_t x = 16 + 16 * static_cast<size_t>(i) + 4 + static_cast<size_t>(c);
                const u8* row = y + r * pitch;
                sum += p010 ? row[2 * x + 1] : row[x];
            }
        sum /= 64;
        if (sum > 160) v |= 1 << i;
        else if (sum >= 96) return -1;
    }
    return v;
}

std::string sps_geometry(const EsStream& s, TestCodec codec) {
    const bool hevc = codec == TestCodec::Hevc;
    std::vector<std::string> seen;
    for (const auto& au : s.aus) {
        for (const Nal& nal : nals_of(s.bytes.data() + au.offset, au.size)) {
            if (nal.n < 2) continue;
            int t = hevc ? (nal.p[0] >> 1) & 0x3f : nal.p[0] & 0x1f;
            if ((!hevc && t == 7) || (hevc && t == 33)) {
                std::string g = hevc ? hevc_geometry(nal.p, nal.n) : h264_geometry(nal.p, nal.n);
                if (g.empty()) return {};
                if (seen.empty() || seen.back() != g) seen.push_back(g);
            }
        }
    }
    std::string out;
    for (usize i = 0; i < seen.size(); ++i) out += (i ? "; " : "") + seen[i];
    return out;
}

std::string decode_order(const EsStream& s, bool video) {
    std::string out;
    for (usize i = 0; i < s.aus.size(); ++i) {
        if (i) out += ' ';
        out += std::to_string(video ? s.aus[i].pts / kFrameHns : static_cast<i64>(i));
    }
    return out;
}

// ------------------------------------------------------------------ cache

namespace {

bool is_video_name(const std::string& n) { return n.rfind("h264_", 0) == 0 || n.rfind("hevc", 0) == 0; }

EsStream generate(const std::string& name) {
    if (const VideoSpec* v = find_video_spec(name)) return make_video(*v);
    if (name == "h264_change") return concat_streams(cached("h264_a"), cached("h264_b"), 24 * kFrameHns, name);
    if (name == "hevc_change") return concat_streams(cached("hevc_a"), cached("hevc_b"), 24 * kFrameHns, name);
    if (name == "hevc_main10_change")
        return concat_streams(cached("hevc_a"), cached("hevc_main10"), 24 * kFrameHns, name);
    for (const auto& a : audio_specs())
        if (name == a.name) return make_aac(a);
    if (name == "aac_lc48.adts") return to_adts(cached("aac_lc48"));
    if (name == "aac_lc48.loas") return to_loas(cached("aac_lc48"));
    for (const auto& m : mpeg_audio_specs())
        if (name == m.name) return write_mpeg_audio(m);
    if (name == "garbage") return make_garbage();
    die("unknown test stream " + name, -1);
}

}  // namespace

const EsStream& cached(const std::string& name) {
    static std::recursive_mutex mu;
    static std::map<std::string, std::unique_ptr<EsStream>> streams;
    std::lock_guard<std::recursive_mutex> lock(mu);
    auto it = streams.find(name);
    if (it != streams.end()) return *it->second;
    auto s = std::make_unique<EsStream>(generate(name));
    const EsStream& ref = *s;
    streams.emplace(name, std::move(s));
    return ref;
}

std::vector<std::string> manifest_names() {
    std::vector<std::string> n;
    for (const auto& v : video_specs())
        if (std::string(v.name).find("bench") == std::string::npos &&
            std::string(v.name).find("_m7_") == std::string::npos)
            n.push_back(v.name);
    n.insert(n.end(), {"h264_change", "hevc_change", "hevc_main10_change"});
    for (const auto& a : audio_specs()) n.push_back(a.name);
    n.insert(n.end(), {"aac_lc48.adts", "aac_lc48.loas"});
    for (const auto& m : mpeg_audio_specs()) n.push_back(m.name);
    n.push_back("garbage");
    return n;
}

std::vector<std::string> m7_stream_names() { return {"h264_m7_720", "h264_m7_1080", "hevc_m7_720"}; }

bool write_manifest(const std::string& dir, int variant) { return write_streams(dir, manifest_names(), variant); }

bool write_streams(const std::string& dir, const std::vector<std::string>& names, int variant) {
    [[NSFileManager defaultManager] createDirectoryAtPath:[NSString stringWithUTF8String:dir.c_str()]
                              withIntermediateDirectories:YES
                                               attributes:nil
                                                    error:nil];
    auto write = [&](const std::string& file, const void* p, usize n) {
        std::ofstream f(dir + "/" + file, std::ios::binary);
        f.write(static_cast<const char*>(p), static_cast<std::streamsize>(n));
        return static_cast<bool>(f);
    };
    bool ok = true;
    for (const auto& name : names) {
        // A variant regenerates the streams whose bytes depend on it.
        EsStream varied;
        const EsStream* s = &cached(name);
        if (variant != 0) {
            if (const VideoSpec* v = find_video_spec(name)) varied = make_video(*v, variant), s = &varied;
            else if (name == "garbage") varied = make_garbage(variant), s = &varied;
        }
        std::ostringstream idx;
        for (const auto& au : s->aus)
            idx << au.offset << ' ' << au.size << ' ' << au.pts << ' ' << au.dts << ' ' << (au.key ? 1 : 0) << '\n';
        if (!s->config.empty()) {
            idx << "cfg ";
            char h[3];
            for (u8 b : s->config) {
                std::snprintf(h, sizeof h, "%02x", b);
                idx << h;
            }
            idx << '\n';
        }
        const std::string order = decode_order(*s, is_video_name(name)) + "\n";
        const std::string is = idx.str();
        ok &= write(name + ".es", s->bytes.data(), s->bytes.size());
        ok &= write(name + ".idx", is.data(), is.size());
        ok &= write(name + ".order", order.data(), order.size());
        if (name == "garbage") ok &= write("garbage.bin", s->bytes.data(), s->bytes.size());
    }
    return ok;
}

}  // namespace vitreo::mediatest
