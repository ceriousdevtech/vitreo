// Media::IPcmConverter on AudioConverter and the portable sample-format /
// channel-matrix code (media/codec/pcm_samples). Expected values come from
// the formats' definitions (mmreg.h), ITU-R BS.775 and the signal itself,
// never from running the converter.

#include "media/codec/pcm_samples.hpp"
#include "media/contracts/pcm_converter.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <cstring>

namespace vitreo::media {
namespace {

std::vector<u8> float_bytes(const std::vector<float>& v) {
    std::vector<u8> b(v.size() * 4);
    std::memcpy(b.data(), v.data(), b.size());
    return b;
}
std::vector<float> floats(const std::vector<u8>& b) {
    std::vector<float> v(b.size() / 4);
    std::memcpy(v.data(), b.data(), v.size() * 4);
    return v;
}

TEST(AtPcmConverter, RateChannelAndFormatConversions) {
    // 1 kHz stereo sine 48000 -> 44100: still 1 kHz (zero crossings).
    {
        PcmFormat in{48000, 2, 32, 32, true, 0x3}, out{44100, 2, 32, 32, true, 0x3};
        auto c = make_pcm_converter();
        ASSERT_TRUE(c->configure(in, out, 30, nullptr));
        std::vector<float> sig;
        for (u32 i = 0; i < 48000; ++i) {
            const float v = 0.5f * static_cast<float>(std::sin(2.0 * M_PI * 1000.0 * i / 48000.0));
            sig.push_back(v);
            sig.push_back(v);
        }
        std::vector<u8> o;
        (void)c->convert(float_bytes(sig), o);
        (void)c->drain(o);
        const auto f = floats(o);
        ASSERT_EQ(f.size() / 2, 44100u);  // floor(48000 * 44100 / 48000)
        int crossings = 0;
        for (usize i = 2 * 1000 + 2; i < f.size() - 2 * 1000; i += 2)
            if ((f[i - 2] < 0) != (f[i] < 0)) ++crossings;
        const double seconds = (f.size() / 2 - 2000) / 44100.0;
        EXPECT_NEAR(crossings / 2.0 / seconds, 1000.0, 0.5);
    }
    // 5.1 -> stereo by BS.775: C and Ls/Rs at -3 dB, LFE omitted (pcm_mix_float's normalised weights).
    {
        PcmFormat in{48000, 6, 32, 32, true, 0x3F}, out{48000, 2, 32, 32, true, 0x3};
        const auto m = codec::pcm_default_matrix(in, out);
        ASSERT_EQ(m.size(), 12u);
        const float l = m[0];
        EXPECT_GT(l, 0.0f);
        EXPECT_FLOAT_EQ(m[1], 0.0f);                       // R into L'
        EXPECT_NEAR(m[2] / l, 0.70710678f, 1e-5);           // C
        EXPECT_FLOAT_EQ(m[3], 0.0f);                       // LFE
        EXPECT_NEAR(m[4] / l, 0.70710678f, 1e-5);           // Ls
        EXPECT_FLOAT_EQ(m[5], 0.0f);                       // Rs into L'
        EXPECT_NEAR(m[6 + 5] / l, 0.70710678f, 1e-5);       // Rs into R'
        EXPECT_NEAR(l * (1 + 2 * 0.70710678f), 1.0f, 1e-5);  // full scale stays within [-1, 1]
    }
    // PCM16 <-> Float exact for representable values; PCM8 / PCM24 round trips exact.
    {
        PcmFormat p16{48000, 1, 16, 16, false, 0}, fl{48000, 1, 32, 32, true, 0};
        std::vector<u8> in;
        for (i32 v : {-32768, -1, 0, 1, 12345, 32767}) {
            const i16 s = static_cast<i16>(v);
            in.push_back(static_cast<u8>(s & 0xFF));
            in.push_back(static_cast<u8>((s >> 8) & 0xFF));
        }
        auto c = make_pcm_converter();
        ASSERT_TRUE(c->configure(p16, fl, 30, nullptr));
        std::vector<u8> o;
        EXPECT_EQ(c->convert(in, o), 6u);
        const auto f = floats(o);
        EXPECT_EQ(f[0], -1.0f);
        EXPECT_EQ(f[3], 1.0f / 32768.0f);
        auto back = make_pcm_converter();
        ASSERT_TRUE(back->configure(fl, p16, 30, nullptr));
        std::vector<u8> o2;
        EXPECT_EQ(back->convert(o, o2), 6u);
        EXPECT_EQ(o2, in);
        for (u16 bits : {8, 24}) {
            PcmFormat p{48000, 1, bits, bits, false, 0};
            std::vector<u8> raw;
            for (int i = 0; i < 64; ++i)
                for (u16 b = 0; b < bits / 8; ++b) raw.push_back(static_cast<u8>(i * 37 + b * 11));
            std::vector<float> fv;
            codec::pcm_unpack(raw, p, fv);
            std::vector<u8> again;
            codec::pcm_pack(fv, p, again);
            EXPECT_EQ(again, raw) << bits;
        }
    }
}

TEST(AtPcmConverter, LatencyIsReported) {
    PcmFormat in{48000, 2, 32, 32, true, 0x3}, out{44100, 2, 32, 32, true, 0x3};
    for (int q : {1, 30, 60}) {
        auto c = make_pcm_converter();
        ASSERT_TRUE(c->configure(in, out, q, nullptr));
        EXPECT_GT(c->latency_frames(), 0u) << q;
        // The first 1024 input frames give floor(1024 * 44100 / 48000) less the withheld frames.
        std::vector<u8> o;
        const usize n = c->convert(std::vector<u8>(1024 * 8, 0), o);
        EXPECT_LE(n, 940u);
        EXPECT_GE(n + c->latency_frames() + 2, 940u) << q;
        (void)c->drain(o);
        EXPECT_GE(o.size() / 8, 940u);
        EXPECT_LE(o.size() / 8, 941u);
    }
    auto same = make_pcm_converter();
    ASSERT_TRUE(same->configure(in, PcmFormat{48000, 2, 16, 16, false, 0x3}, 30, nullptr));
    EXPECT_EQ(same->latency_frames(), 0u);
}

}  // namespace
}  // namespace vitreo::media
