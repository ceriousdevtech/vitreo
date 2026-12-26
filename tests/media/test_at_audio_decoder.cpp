// SPDX-License-Identifier: LGPL-2.1-only
//
// IAudioDecoder on AudioConverter, over the in-tree test media
// (tests/media/mf_test_media).

#include "media/mf_test_media.hpp"

#include "media/codec/aac_config.hpp"
#include "media/contracts/audio_decoder.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <cstring>

using namespace vitreo;
using namespace vitreo::media;
using vitreo::mediatest::cached;
using vitreo::mediatest::EsStream;

namespace {

std::span<const u8> au(const EsStream& s, usize i) {
    return std::span<const u8>(s.bytes.data() + s.aus[i].offset, s.aus[i].size);
}

std::unique_ptr<IAudioDecoder> aac(const std::string& name, SampleFormat out = SampleFormat::Float32, u32 mask = 0) {
    AudioDecoderConfig c;
    c.codec = AudioCodec::Aac;
    c.audio_specific_config = cached(name).config;
    c.output = out;
    c.wave_channel_mask = mask;
    std::string err;
    auto d = create_audio_decoder(c, err);
    EXPECT_TRUE(d) << err;
    return d;
}

struct Decoded {
    std::vector<u32> frames;
    std::vector<float> pcm;  // Float32 interleaved
};

Decoded decode_all(IAudioDecoder& d, const EsStream& s, usize from = 0) {
    Decoded r;
    for (usize i = from; i < s.aus.size(); ++i) {
        std::vector<u8> bytes;
        u32 n = 0;
        EXPECT_TRUE(d.decode(au(s, i), bytes, n)) << i;
        r.frames.push_back(n);
        const usize at = r.pcm.size();
        r.pcm.resize(at + bytes.size() / 4);
        std::memcpy(r.pcm.data() + at, bytes.data(), bytes.size() / 4 * 4);
    }
    return r;
}

// Goertzel power of one channel at hz.
double power(const std::vector<float>& pcm, u32 channels, u32 ch, double rate, double hz, usize from) {
    const double w = 2 * M_PI * hz / rate, k = 2 * std::cos(w);
    double s1 = 0, s2 = 0;
    for (usize i = from; i * channels + ch < pcm.size(); ++i) {
        const double s0 = pcm[i * channels + ch] + k * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return s1 * s1 + s2 * s2 - k * s1 * s2;
}

u64 sum(const std::vector<u32>& v) {
    u64 t = 0;
    for (u32 x : v) t += x;
    return t;
}

TEST(AtAudioDecoder, AacFramesPerPacket) {
    // Windows' AAC decoder yields one output per access unit, 1024 (LC) /
    // 2048 (HE) frames, from AU 0, nothing trimmed (mf_audio_mft_probe
    // "aac_lc48: outputs=60 frames=61440 first_time=0"). AudioToolbox does
    // the same for AAC-LC; for HE-AAC (v1 and v2) it removes 962 samples of
    // SBR delay from the first packet (host fact the AAC MFT builds on).
    struct Want {
        const char* name;
        u32 per_packet, rate;
        u16 channels;
        u32 delay;
    };
    for (const Want& w : {Want{"aac_lc48", 1024, 48000, 2, 0}, Want{"aac_lc44m", 1024, 44100, 1, 0},
                          Want{"aac_he48", 2048, 48000, 2, 962}, Want{"aac_he2_48", 2048, 48000, 2, 962},
                          Want{"aac_51", 1024, 48000, 6, 0}}) {
        SCOPED_TRACE(w.name);
        auto d = aac(w.name);
        ASSERT_TRUE(d);
        EXPECT_EQ(d->output_rate(), w.rate);
        EXPECT_EQ(d->output_channels(), w.channels);
        EXPECT_EQ(d->bytes_per_frame(), 4u * w.channels);
        auto r = decode_all(*d, cached(w.name));
        ASSERT_FALSE(r.frames.empty());
        EXPECT_EQ(r.frames[0], w.per_packet - w.delay);
        for (usize i = 1; i < r.frames.size(); ++i) EXPECT_EQ(r.frames[i], w.per_packet) << i;
        EXPECT_EQ(sum(r.frames), u64{w.per_packet} * cached(w.name).aus.size() - w.delay);
    }
}

TEST(AtAudioDecoder, AacSineMatchesEncoderInput) {
    auto d = aac("aac_lc48");
    auto r = decode_all(*d, cached("aac_lc48"));
    const double at = power(r.pcm, 2, 0, 48000, 1000, 2048);
    for (double other : {700.0, 1400.0, 3000.0}) EXPECT_GT(at, 100 * power(r.pcm, 2, 0, 48000, other, 2048)) << other;
}

TEST(AtAudioDecoder, Aac51WaveOrder) {
    // aac_51 input channel k (MPEG 5.1 A = WAVE order L R C LFE Ls Rs)
    // carries 300 * (k + 1) Hz; decoded with the WAVE 5.1 mask, output
    // channel k carries tone k. The LFE channel is band-limited by the
    // encoder, so its 1200 Hz tone is checked only for absence elsewhere.
    auto map = codec::aac_channel_map(6);
    ASSERT_TRUE(map);
    auto d = aac("aac_51", SampleFormat::Float32, map->wave_mask);
    ASSERT_TRUE(d);
    auto r = decode_all(*d, cached("aac_51"));
    for (u32 ch = 0; ch < 6; ++ch) {
        if (ch == 3) continue;
        SCOPED_TRACE(ch);
        int best = -1;
        double best_p = 0;
        for (int tone = 0; tone < 6; ++tone) {
            const double p = power(r.pcm, 6, ch, 48000, 300.0 * (tone + 1), 2048);
            if (p > best_p) best_p = p, best = tone;
        }
        EXPECT_EQ(best, static_cast<int>(ch));
    }
}

TEST(AtAudioDecoder, MpegFramesPerPacket) {
    struct Want {
        const char* name;
        AudioCodec codec;
        u32 rate;
        u16 ch;
        u32 samples, delay;
    };
    // Delays: the AudioToolbox fact pinned by MfTestMedia.MpegAudioFramesFromSpec.
    for (const Want& w : {Want{"mp3_44s", AudioCodec::MpegLayer3, 44100, 2, 1152, 529},
                          Want{"mp3_22m", AudioCodec::MpegLayer3, 22050, 1, 576, 529},
                          Want{"mp2_48s", AudioCodec::MpegLayer2, 48000, 2, 1152, 241},
                          Want{"mp1_44s", AudioCodec::MpegLayer1, 44100, 2, 384, 241},
                          Want{"mp2_24m", AudioCodec::MpegLayer2, 24000, 1, 1152, 241}}) {
        SCOPED_TRACE(w.name);
        AudioDecoderConfig c;
        c.codec = w.codec;
        c.sample_rate = w.rate;
        c.channels = w.ch;
        std::string err;
        auto d = create_audio_decoder(c, err);
        ASSERT_TRUE(d) << err;
        const EsStream& s = cached(w.name);
        auto r = decode_all(*d, s);
        EXPECT_EQ(r.frames[0], w.samples - w.delay);
        for (usize i = 1; i < r.frames.size(); ++i) EXPECT_EQ(r.frames[i], w.samples) << i;
        EXPECT_EQ(sum(r.frames), u64{w.samples} * s.aus.size() - w.delay);
        float peak = 0;
        for (float v : r.pcm) peak = std::max(peak, std::fabs(v));
        EXPECT_EQ(peak, 0.0f);
        // PCM 16 and 8 outputs have the same frame counts.
        for (SampleFormat f : {SampleFormat::Pcm16, SampleFormat::Pcm8}) {
            c.output = f;
            auto p = create_audio_decoder(c, err);
            ASSERT_TRUE(p) << err;
            EXPECT_EQ(p->bytes_per_frame(), (f == SampleFormat::Pcm16 ? 2u : 1u) * w.ch);
            std::vector<u8> bytes;
            u32 n = 0;
            ASSERT_TRUE(p->decode(au(s, 0), bytes, n));
            EXPECT_EQ(n, w.samples - w.delay);
            EXPECT_EQ(bytes.size(), usize{n} * p->bytes_per_frame());
            if (f == SampleFormat::Pcm8) {
                for (u8 b : bytes) EXPECT_EQ(b, 0x80) << "unsigned 8-bit silence";
            }
        }
    }
}

TEST(AtAudioDecoder, OutputChannelsOtherThanTheStreams) {
    // output_channels: mono MPEG to stereo, 5.1 AAC downmixed to stereo,
    // stereo MP3 to mono; frame counts are the stream's.
    {
        AudioDecoderConfig c;
        c.codec = AudioCodec::MpegLayer2;
        c.sample_rate = 24000;
        c.channels = 1;
        c.output_channels = 2;
        std::string err;
        auto d = create_audio_decoder(c, err);
        ASSERT_TRUE(d) << err;
        EXPECT_EQ(d->output_channels(), 2u);
        EXPECT_EQ(d->bytes_per_frame(), 8u);
        std::vector<u8> b;
        u32 n = 0;
        ASSERT_TRUE(d->decode(au(cached("mp2_24m"), 0), b, n));
        EXPECT_EQ(b.size(), usize{n} * 8);
    }
    {
        auto map = codec::aac_channel_map(6);
        ASSERT_TRUE(map);
        AudioDecoderConfig c;
        c.codec = AudioCodec::Aac;
        c.audio_specific_config = cached("aac_51").config;
        c.wave_channel_mask = map->wave_mask;
        c.output_channels = 2;
        c.output = SampleFormat::Pcm16;
        std::string err;
        auto d = create_audio_decoder(c, err);
        ASSERT_TRUE(d) << err;
        EXPECT_EQ(d->bytes_per_frame(), 4u);
        u64 frames = 0;
        double energy = 0;
        for (usize i = 0; i < cached("aac_51").aus.size(); ++i) {
            std::vector<u8> b;
            u32 n = 0;
            ASSERT_TRUE(d->decode(au(cached("aac_51"), i), b, n));
            ASSERT_EQ(b.size(), usize{n} * 4);
            frames += n;
            for (usize k = 0; k + 1 < b.size(); k += 2) {
                const i16 v = static_cast<i16>(b[k] | (b[k + 1] << 8));
                energy += double(v) * v;
            }
        }
        EXPECT_EQ(frames, u64{1024} * cached("aac_51").aus.size());
        EXPECT_GT(energy, 0.0) << "the tones survive the downmix";
    }
    {
        AudioDecoderConfig c;
        c.codec = AudioCodec::MpegLayer3;
        c.sample_rate = 44100;
        c.channels = 2;
        c.output_channels = 1;
        c.output = SampleFormat::Pcm8;
        std::string err;
        auto d = create_audio_decoder(c, err);
        ASSERT_TRUE(d) << err;
        std::vector<u8> b;
        u32 n = 0;
        ASSERT_TRUE(d->decode(au(cached("mp3_44s"), 0), b, n));
        EXPECT_EQ(b.size(), usize{n});
        for (u8 x : b) EXPECT_EQ(x, 0x80);
    }
    AudioDecoderConfig bad;
    bad.codec = AudioCodec::MpegLayer2;
    bad.sample_rate = 48000;
    bad.channels = 2;
    bad.output_channels = 6;
    std::string err;
    EXPECT_FALSE(create_audio_decoder(bad, err));
    EXPECT_FALSE(err.empty());
}

TEST(AtAudioDecoder, ResetRestartsCleanly) {
    const EsStream& s = cached("aac_lc48");
    auto d = aac("aac_lc48");
    for (usize i = 0; i < 10; ++i) {
        std::vector<u8> b;
        u32 n = 0;
        ASSERT_TRUE(d->decode(au(s, i), b, n));
    }
    d->reset();
    auto r = decode_all(*d, s, 10);
    for (u32 n : r.frames) EXPECT_EQ(n, 1024u);
    // MPEG: the decoder delay is removed again after a reset.
    AudioDecoderConfig c;
    c.codec = AudioCodec::MpegLayer3;
    c.sample_rate = 44100;
    c.channels = 2;
    std::string err;
    auto m = create_audio_decoder(c, err);
    ASSERT_TRUE(m);
    const EsStream& mp3 = cached("mp3_44s");
    std::vector<u8> b;
    u32 n = 0;
    ASSERT_TRUE(m->decode(au(mp3, 0), b, n));
    ASSERT_TRUE(m->decode(au(mp3, 1), b, n));
    m->reset();
    ASSERT_TRUE(m->decode(au(mp3, 2), b, n));
    EXPECT_EQ(n, 1152u - 529u);
}

TEST(AtAudioDecoder, BadConfigFails) {
    AudioDecoderConfig c;
    c.codec = AudioCodec::Aac;
    // AAC Main (object type 1), 48 kHz stereo.
    c.audio_specific_config = {0x09, 0x90};
    std::string err;
    auto d = create_audio_decoder(c, err);
    EXPECT_FALSE(d);
    EXPECT_FALSE(err.empty());
    c.audio_specific_config = {0x12};
    err.clear();
    EXPECT_FALSE(create_audio_decoder(c, err));
    EXPECT_EQ(err, "AudioSpecificConfig unparsable");
    // An empty packet is refused without touching the converter.
    auto ok = aac("aac_lc48");
    std::vector<u8> b;
    u32 n = 7;
    EXPECT_FALSE(ok->decode({}, b, n));
    EXPECT_EQ(n, 0u);
}

}  // namespace
