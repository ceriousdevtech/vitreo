// SPDX-License-Identifier: LGPL-2.1-only
//
// IAudioDecoder on AudioConverter.
//
// Contract sources: Apple AudioToolbox (AudioConverterNew,
// AudioConverterFillComplexBuffer and its input data proc: returning a
// non-zero status ends the call with the frames produced so far and keeps
// the converter's state; AudioConverterReset; kAudioConverterDecompression
// MagicCookie; kAudioConverterOutputChannelLayout;
// kAudioFormatProperty_FormatList for the HE-AAC / HE-AAC v2 layer of a
// cookie, kAudioFormatProperty_FormatInfo), ISO/IEC 14496-3 1.6.2.1 and
// ISO/IEC 14496-1 7.2.6.5 (the AudioSpecificConfig and the ES_Descriptor
// cookie, media/codec/aac_config).

#import <AudioToolbox/AudioToolbox.h>

#include "media/codec/aac_config.hpp"
#include "media/codec/pcm_mix.hpp"
#include "media/contracts/audio_decoder.hpp"

#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::media {

namespace {

constexpr OSStatus kNoMoreInputNow = 'vtnd';

struct Feed {
    std::span<const u8> packet;
    bool given{false};
    AudioStreamPacketDescription desc{};
};

OSStatus feed_proc(AudioConverterRef, UInt32* packets, AudioBufferList* io, AudioStreamPacketDescription** desc,
                   void* user) {
    auto* f = static_cast<Feed*>(user);
    if (f->given) {
        *packets = 0;
        return kNoMoreInputNow;
    }
    f->given = true;
    io->mNumberBuffers = 1;
    io->mBuffers[0].mData = const_cast<u8*>(f->packet.data());
    io->mBuffers[0].mDataByteSize = static_cast<UInt32>(f->packet.size());
    f->desc = {0, 0, static_cast<UInt32>(f->packet.size())};
    if (desc) *desc = &f->desc;
    *packets = 1;
    return noErr;
}

std::string status_text(const char* what, OSStatus st) {
    char cc[5] = {static_cast<char>(st >> 24), static_cast<char>(st >> 16), static_cast<char>(st >> 8),
                  static_cast<char>(st), 0};
    bool printable = true;
    for (int i = 0; i < 4; ++i) printable &= cc[i] >= 32 && cc[i] < 127;
    std::string s = std::string(what) + " " + std::to_string(st);
    if (printable) s += std::string(" '") + cc + "'";
    return s;
}

/// Channel-count conversion after the converter: the converter decodes to
/// Float32 at the stream's channels, media/codec/pcm_mix converts to the
/// requested channels and sample format.
struct Remix {
    u16 out_channels{0};
    u32 in_mask{0};
    codec::PcmFormat format{codec::PcmFormat::F32};
};

class AtAudioDecoder final : public IAudioDecoder {
public:
    AtAudioDecoder(AudioConverterRef c, const AudioStreamBasicDescription& out, std::optional<Remix> remix)
        : m_conv(c), m_out(out), m_remix(remix) {
        m_scratch.resize(4096u * m_out.mBytesPerFrame);
    }
    ~AtAudioDecoder() override { AudioConverterDispose(m_conv); }

    bool decode(std::span<const u8> packet, std::vector<u8>& pcm, u32& frames) override {
        frames = 0;
        if (packet.empty()) return false;
        const usize start = pcm.size();
        std::vector<u8> native;
        std::vector<u8>& sink = m_remix ? native : pcm;
        Feed f{packet};
        for (;;) {
            AudioBufferList bl;
            bl.mNumberBuffers = 1;
            bl.mBuffers[0].mNumberChannels = m_out.mChannelsPerFrame;
            bl.mBuffers[0].mDataByteSize = static_cast<UInt32>(m_scratch.size());
            bl.mBuffers[0].mData = m_scratch.data();
            UInt32 n = static_cast<UInt32>(m_scratch.size() / m_out.mBytesPerFrame);
            const OSStatus st = AudioConverterFillComplexBuffer(m_conv, feed_proc, &f, &n, &bl, nullptr);
            if (n > 0) {
                const usize bytes = usize{n} * m_out.mBytesPerFrame;
                sink.insert(sink.end(), m_scratch.begin(), m_scratch.begin() + static_cast<std::ptrdiff_t>(bytes));
                frames += n;
            }
            if (st == kNoMoreInputNow || (st == noErr && n == 0)) break;
            if (st != noErr) {
                pcm.resize(start);
                frames = 0;
                return false;
            }
        }
        if (m_remix) {
            std::vector<float> in(native.size() / 4), mixed;
            std::memcpy(in.data(), native.data(), in.size() * 4);
            if (!codec::pcm_mix_float(in, frames, static_cast<u16>(m_out.mChannelsPerFrame), m_remix->in_mask,
                                      m_remix->out_channels, mixed)) {
                frames = 0;
                return false;
            }
            codec::pcm_from_float(mixed, m_remix->format, pcm);
        }
        return true;
    }

    void reset() override { AudioConverterReset(m_conv); }
    u32 output_rate() const override { return static_cast<u32>(m_out.mSampleRate); }
    u16 output_channels() const override {
        return m_remix ? m_remix->out_channels : static_cast<u16>(m_out.mChannelsPerFrame);
    }
    u32 bytes_per_frame() const override {
        if (!m_remix) return m_out.mBytesPerFrame;
        const u32 bps = m_remix->format == codec::PcmFormat::F32 ? 4 : m_remix->format == codec::PcmFormat::S16 ? 2 : 1;
        return bps * m_remix->out_channels;
    }

private:
    AudioConverterRef m_conv;
    AudioStreamBasicDescription m_out;
    std::optional<Remix> m_remix;
    std::vector<u8> m_scratch;
};

}  // namespace

std::unique_ptr<IAudioDecoder> create_audio_decoder(const AudioDecoderConfig& cfg, std::string& error) {
    AudioStreamBasicDescription in{};
    std::vector<u8> cookie;
    if (cfg.codec == AudioCodec::Aac) {
        auto asc = codec::parse_asc(cfg.audio_specific_config);
        if (!asc) {
            error = "AudioSpecificConfig unparsable";
            return nullptr;
        }
        cookie = codec::es_descriptor_cookie(cfg.audio_specific_config);
        // The cookie's format list (specifier AudioFormatInfo): HE-AAC v2 /
        // HE-AAC / AAC layers, best first.
        AudioFormatInfo info{};
        info.mASBD.mFormatID = kAudioFormatMPEG4AAC;
        info.mASBD.mSampleRate = asc->sample_rate;
        info.mASBD.mChannelsPerFrame = asc->channel_configuration ? codec::aac_channel_count(asc->channel_configuration)
                                                                  : asc->pce_channels;
        info.mMagicCookie = cookie.data();
        info.mMagicCookieSize = static_cast<UInt32>(cookie.size());
        UInt32 size = 0;
        OSStatus st = AudioFormatGetPropertyInfo(kAudioFormatProperty_FormatList, sizeof info, &info, &size);
        if (st != noErr || size < sizeof(AudioFormatListItem)) {
            error = status_text("kAudioFormatProperty_FormatList", st);
            return nullptr;
        }
        std::vector<AudioFormatListItem> list(size / sizeof(AudioFormatListItem));
        st = AudioFormatGetProperty(kAudioFormatProperty_FormatList, sizeof info, &info, &size, list.data());
        if (st != noErr) {
            error = status_text("kAudioFormatProperty_FormatList", st);
            return nullptr;
        }
        in = list[0].mASBD;
    } else {
        in.mFormatID = cfg.codec == AudioCodec::MpegLayer1   ? kAudioFormatMPEGLayer1
                       : cfg.codec == AudioCodec::MpegLayer2 ? kAudioFormatMPEGLayer2
                                                             : kAudioFormatMPEGLayer3;
        in.mSampleRate = cfg.sample_rate;
        in.mChannelsPerFrame = cfg.channels;
        UInt32 size = sizeof in;
        const OSStatus st = AudioFormatGetProperty(kAudioFormatProperty_FormatInfo, 0, nullptr, &size, &in);
        if (st != noErr) {
            error = status_text("kAudioFormatProperty_FormatInfo", st);
            return nullptr;
        }
    }
    AudioStreamBasicDescription out{};
    out.mSampleRate = in.mSampleRate;
    out.mFormatID = kAudioFormatLinearPCM;
    out.mChannelsPerFrame = in.mChannelsPerFrame;
    std::optional<Remix> remix;
    if (cfg.output_channels != 0 && cfg.output_channels != in.mChannelsPerFrame) {
        if (cfg.output_channels > 2) {
            error = "output channels " + std::to_string(cfg.output_channels) + " from " +
                    std::to_string(in.mChannelsPerFrame) + " unsupported";
            return nullptr;
        }
        remix = Remix{cfg.output_channels, cfg.wave_channel_mask,
                      cfg.output == SampleFormat::Float32 ? codec::PcmFormat::F32
                      : cfg.output == SampleFormat::Pcm16 ? codec::PcmFormat::S16
                                                          : codec::PcmFormat::U8};
    }
    switch (remix ? SampleFormat::Float32 : cfg.output) {
        case SampleFormat::Float32:
            out.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
            out.mBitsPerChannel = 32;
            break;
        case SampleFormat::Pcm16:
            out.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
            out.mBitsPerChannel = 16;
            break;
        case SampleFormat::Pcm8:
            // WAVE 8-bit PCM is unsigned (mmreg.h WAVE_FORMAT_PCM).
            out.mFormatFlags = kAudioFormatFlagIsPacked;
            out.mBitsPerChannel = 8;
            break;
    }
    out.mBytesPerFrame = out.mBytesPerPacket = out.mBitsPerChannel / 8 * out.mChannelsPerFrame;
    out.mFramesPerPacket = 1;
    if (out.mChannelsPerFrame == 0) {
        error = "no channels";
        return nullptr;
    }
    AudioConverterRef conv = nullptr;
    OSStatus st = AudioConverterNew(&in, &out, &conv);
    if (st != noErr) {
        error = status_text("AudioConverterNew", st);
        return nullptr;
    }
    if (!cookie.empty()) {
        st = AudioConverterSetProperty(conv, kAudioConverterDecompressionMagicCookie,
                                       static_cast<UInt32>(cookie.size()), cookie.data());
        if (st != noErr) {
            AudioConverterDispose(conv);
            error = status_text("kAudioConverterDecompressionMagicCookie", st);
            return nullptr;
        }
    }
    if (out.mChannelsPerFrame > 2 && cfg.wave_channel_mask) {
        // The decoded channels in WAVE order (a downmix reads them by this mask too).
        AudioChannelLayout layout{};
        layout.mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelBitmap;
        // CoreAudio's channel bitmap (kAudioChannelBit_*) uses the WAVE
        // speaker bit positions for the 18 WAVE speakers.
        layout.mChannelBitmap = cfg.wave_channel_mask;
        st = AudioConverterSetProperty(conv, kAudioConverterOutputChannelLayout, sizeof layout, &layout);
        if (st != noErr) {
            AudioConverterDispose(conv);
            error = status_text("kAudioConverterOutputChannelLayout", st);
            return nullptr;
        }
    }
    return std::make_unique<AtAudioDecoder>(conv, out, remix);
}

}  // namespace vitreo::media
