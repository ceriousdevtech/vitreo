// SPDX-License-Identifier: LGPL-2.1-only
//
// IPcmConverter on AudioConverter.
//
// Contract sources: Apple AudioToolbox AudioConverter.h (AudioConverterNew
// for linear PCM to linear PCM at another sample rate;
// AudioConverterFillComplexBuffer and its input data proc: a non-zero
// status ends the call with the frames produced so far and keeps the
// converter's state, noErr with zero packets ends the stream;
// AudioConverterReset; kAudioConverterPrimeMethod: kConverterPrimeMethod_
// Normal = zero-latency output, the leading frames assumed silent, the
// lookahead withheld until more input or the end; kAudioConverterPrimeInfo;
// kAudioConverterSampleRateConverterComplexity _Linear / _Normal;
// kAudioConverterSampleRateConverterQuality _High / _Max).
//
// Sample formats and the channel matrix are portable code
// (media/codec/pcm_samples); AudioConverter does only the rate, on 32-bit
// float frames of the output channel count. Same-rate conversions do not
// use it.
//
// Quality (Learn "Audio Resampler DSP": MFPKEY_WMRESAMP_FILTERQUALITY 1..60,
// default 30, the half filter length): 1..8 use the linear converter (a
// one-frame lookahead), 9..40 the normal converter at High quality (33
// frames), 41 and up the normal converter at Max quality (49 frames); the
// lookaheads are AudioToolbox's (kAudioConverterPrimeInfo), chosen as the
// nearest to Windows' recorded withheld frames (mf_m5_converter_probe
// "Resampler rate ... after in 0 out ... frames=910" = 33 input frames at
// quality 30; "quality ... q1 ... frames=939", "q60 ... frames=880").

#import <AudioToolbox/AudioToolbox.h>

#include "media/codec/pcm_samples.hpp"
#include "media/contracts/pcm_converter.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

namespace vitreo::media {

namespace {

constexpr OSStatus kNoMoreInputNow = 'vtpn';
constexpr UInt32 kChunkFrames = 4096;

struct Feed {
    const std::vector<float>* pending{nullptr};
    usize pos{0};  // frames of *pending handed out
    u16 channels{0};
    bool end{false};
};

OSStatus feed_proc(AudioConverterRef, UInt32* packets, AudioBufferList* io, AudioStreamPacketDescription**, void* user) {
    auto* f = static_cast<Feed*>(user);
    const usize total = f->pending->size() / f->channels;
    const usize avail = total - f->pos;
    if (avail == 0) {
        *packets = 0;
        io->mBuffers[0].mData = nullptr;
        io->mBuffers[0].mDataByteSize = 0;
        return f->end ? noErr : kNoMoreInputNow;
    }
    const UInt32 n = static_cast<UInt32>(std::min<usize>(avail, *packets));
    // The input proc's buffer must stay valid until the next call: it points
    // into *pending, which the caller keeps until the fill returns.
    io->mBuffers[0].mData = const_cast<float*>(f->pending->data() + f->pos * f->channels);
    io->mBuffers[0].mDataByteSize = n * f->channels * 4u;
    io->mBuffers[0].mNumberChannels = f->channels;
    *packets = n;
    f->pos += n;
    return noErr;
}

AudioStreamBasicDescription float_asbd(f64 rate, u16 ch) {
    AudioStreamBasicDescription d{};
    d.mSampleRate = rate;
    d.mFormatID = kAudioFormatLinearPCM;
    d.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    d.mBytesPerPacket = 4u * ch;
    d.mFramesPerPacket = 1;
    d.mBytesPerFrame = 4u * ch;
    d.mChannelsPerFrame = ch;
    d.mBitsPerChannel = 32;
    return d;
}

bool format_ok(const PcmFormat& f) {
    if (f.rate == 0 || f.channels == 0) return false;
    if (f.is_float) return f.bits == 32;
    return f.bits == 8 || f.bits == 16 || f.bits == 24 || f.bits == 32;
}

class AtPcmConverter final : public IPcmConverter {
public:
    ~AtPcmConverter() override { dispose(); }

    bool configure(const PcmFormat& in, const PcmFormat& out, int quality, const std::vector<float>* matrix) override {
        dispose();
        if (!format_ok(in) || !format_ok(out)) return false;
        m_in = in;
        m_out = out;
        if (matrix) {
            if (matrix->size() != usize{in.channels} * out.channels) return false;
            m_matrix = *matrix;
        } else {
            m_matrix = codec::pcm_default_matrix(in, out);
        }
        m_identity_matrix = in.channels == out.channels && m_matrix == codec::pcm_default_matrix(in, in);
        m_latency = 0;
        if (in.rate == out.rate) return true;
        const AudioStreamBasicDescription a = float_asbd(in.rate, out.channels);
        const AudioStreamBasicDescription b = float_asbd(out.rate, out.channels);
        if (AudioConverterNew(&a, &b, &m_conv) != noErr || !m_conv) {
            m_conv = nullptr;
            return false;
        }
        const int q = std::clamp(quality, 1, 60);
        UInt32 complexity = q <= 8 ? kAudioConverterSampleRateConverterComplexity_Linear
                                   : kAudioConverterSampleRateConverterComplexity_Normal;
        UInt32 aq = q <= 40 ? kAudioConverterQuality_High : kAudioConverterQuality_Max;
        (void)AudioConverterSetProperty(m_conv, kAudioConverterSampleRateConverterComplexity, sizeof complexity, &complexity);
        (void)AudioConverterSetProperty(m_conv, kAudioConverterSampleRateConverterQuality, sizeof aq, &aq);
        // The lookahead: the leading frames latency mode would add.
        UInt32 prime = kConverterPrimeMethod_None;
        (void)AudioConverterSetProperty(m_conv, kAudioConverterPrimeMethod, sizeof prime, &prime);
        AudioConverterPrimeInfo info{};
        UInt32 sz = sizeof info;
        if (AudioConverterGetProperty(m_conv, kAudioConverterPrimeInfo, &sz, &info) == noErr) m_latency = info.leadingFrames;
        prime = kConverterPrimeMethod_Normal;
        (void)AudioConverterSetProperty(m_conv, kAudioConverterPrimeMethod, sizeof prime, &prime);
        return true;
    }

    usize convert(std::span<const u8> in, std::vector<u8>& out) override {
        std::vector<float> f, mixed;
        codec::pcm_unpack(in, m_in, f);
        const u32 frames = static_cast<u32>(f.size() / std::max<u16>(m_in.channels, 1));
        const std::vector<float>* src = &f;
        if (!m_identity_matrix) {
            codec::pcm_apply_matrix(f, frames, m_in.channels, m_out.channels, m_matrix, mixed);
            src = &mixed;
        }
        if (!m_conv) {
            codec::pcm_pack(*src, m_out, out);
            return frames;
        }
        m_pending.insert(m_pending.end(), src->begin(), src->end());
        return fill(false, out);
    }

    usize drain(std::vector<u8>& out) override {
        if (!m_conv) return 0;
        const usize n = fill(true, out);
        reset();
        return n;
    }

    void reset() override {
        m_pending.clear();
        if (m_conv) (void)AudioConverterReset(m_conv);
    }

    u32 latency_frames() const override { return m_latency; }

private:
    usize fill(bool end, std::vector<u8>& out) {
        Feed feed{&m_pending, 0, m_out.channels, end};
        std::vector<float> chunk(usize{kChunkFrames} * m_out.channels);
        usize total = 0;
        for (;;) {
            AudioBufferList list{};
            list.mNumberBuffers = 1;
            list.mBuffers[0].mNumberChannels = m_out.channels;
            list.mBuffers[0].mData = chunk.data();
            list.mBuffers[0].mDataByteSize = static_cast<UInt32>(chunk.size() * 4);
            UInt32 frames = kChunkFrames;
            const OSStatus st = AudioConverterFillComplexBuffer(m_conv, feed_proc, &feed, &frames, &list, nullptr);
            if (frames) {
                codec::pcm_pack(std::span<const float>(chunk.data(), usize{frames} * m_out.channels), m_out, out);
                total += frames;
            }
            if (st != noErr || frames < kChunkFrames) break;
        }
        // AudioConverter has copied what it took; keep the rest for later.
        m_pending.erase(m_pending.begin(), m_pending.begin() + static_cast<std::ptrdiff_t>(feed.pos * m_out.channels));
        return total;
    }

    void dispose() {
        if (m_conv) (void)AudioConverterDispose(m_conv);
        m_conv = nullptr;
        m_pending.clear();
    }

    AudioConverterRef m_conv{nullptr};
    PcmFormat m_in, m_out;
    std::vector<float> m_matrix;
    bool m_identity_matrix{true};
    std::vector<float> m_pending;  // mixed input frames AudioConverter has not taken
    u32 m_latency{0};
};

}  // namespace

std::unique_ptr<IPcmConverter> make_pcm_converter() { return std::make_unique<AtPcmConverter>(); }

}  // namespace vitreo::media
