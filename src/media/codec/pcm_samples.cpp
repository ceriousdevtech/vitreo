// SPDX-License-Identifier: LGPL-2.1-only

#include "media/codec/pcm_samples.hpp"

#include "media/codec/pcm_mix.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vitreo::media::codec {

namespace {

constexpr u32 kFrontLeft = 0x1, kFrontRight = 0x2, kFrontCenter = 0x4;

u32 mask_of(const media::PcmFormat& f) {
    const u32 m = f.channel_mask;
    if (m != 0 && static_cast<u16>(__builtin_popcount(m)) == f.channels) return m;
    return pcm_default_mask(f.channels);
}

// Index of speaker @p bit among the channels of @p mask, or -1.
int channel_of(u32 mask, u32 bit) {
    if ((mask & bit) == 0) return -1;
    return __builtin_popcount(mask & (bit - 1));
}

}  // namespace

u32 pcm_default_mask(u16 ch) {
    // ksmedia.h KSAUDIO_SPEAKER_* (the layouts mfplat assumes, recorded by
    // mf_m1_types_probe "default mask N channels").
    switch (ch) {
        case 1: return 0x4;
        case 2: return 0x3;
        case 3: return 0x7;
        case 4: return 0x33;
        case 5: return 0x37;
        case 6: return 0x3F;
        case 7: return 0x13F;
        case 8: return 0x63F;
        default: return 0;
    }
}

void pcm_unpack(std::span<const u8> in, const media::PcmFormat& f, std::vector<float>& out) {
    const u32 bps = f.bits / 8u;
    const u32 block = f.block();
    if (bps == 0 || block == 0) return;
    const usize samples = (in.size() / block) * f.channels;
    out.reserve(out.size() + samples);
    const u8* p = in.data();
    for (usize i = 0; i < samples; ++i, p += bps) {
        float v = 0;
        if (f.is_float) {
            std::memcpy(&v, p, 4);
        } else {
            switch (bps) {
                case 1: v = static_cast<float>(static_cast<int>(p[0]) - 128) / 128.0f; break;
                case 2: {
                    i16 s;
                    std::memcpy(&s, p, 2);
                    v = static_cast<float>(s) / 32768.0f;
                    break;
                }
                case 3: {
                    const u32 raw = static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8) | (static_cast<u32>(p[2]) << 16);
                    const i32 s = static_cast<i32>(raw << 8) >> 8;
                    v = static_cast<float>(s) / 8388608.0f;
                    break;
                }
                default: {
                    i32 s;
                    std::memcpy(&s, p, 4);
                    v = static_cast<float>(static_cast<double>(s) / 2147483648.0);
                    break;
                }
            }
        }
        out.push_back(v);
    }
}

void pcm_pack(std::span<const float> in, const media::PcmFormat& f, std::vector<u8>& out) {
    const u32 bps = f.bits / 8u;
    if (bps == 0) return;
    const usize at = out.size();
    out.resize(at + in.size() * bps);
    u8* p = out.data() + at;
    for (float v : in) {
        if (f.is_float) {
            std::memcpy(p, &v, 4);
        } else {
            const double full = std::ldexp(1.0, static_cast<int>(f.bits) - 1);
            const double s = std::clamp(std::nearbyint(static_cast<double>(v) * full), -full, full - 1.0);
            const i64 iv = static_cast<i64>(s);
            switch (bps) {
                case 1: p[0] = static_cast<u8>(iv + 128); break;
                case 2: {
                    const i16 x = static_cast<i16>(iv);
                    std::memcpy(p, &x, 2);
                    break;
                }
                case 3:
                    p[0] = static_cast<u8>(iv & 0xFF);
                    p[1] = static_cast<u8>((iv >> 8) & 0xFF);
                    p[2] = static_cast<u8>((iv >> 16) & 0xFF);
                    break;
                default: {
                    const i32 x = static_cast<i32>(iv);
                    std::memcpy(p, &x, 4);
                    break;
                }
            }
        }
        p += bps;
    }
}

std::vector<float> pcm_default_matrix(const media::PcmFormat& in, const media::PcmFormat& out) {
    const u16 ic = in.channels, oc = out.channels;
    std::vector<float> m(usize{ic} * oc, 0.0f);
    if (ic == 0 || oc == 0) return m;
    const u32 im = mask_of(in), om = mask_of(out);
    if (ic == oc && im == om) {
        for (u16 c = 0; c < ic; ++c) m[usize{c} * ic + c] = 1.0f;
        return m;
    }
    if (oc <= 2) {
        // The BS.775 mix of pcm_mix_float, read off one unit impulse per
        // input channel (its weights are linear in the input).
        for (u16 c = 0; c < ic; ++c) {
            std::vector<float> imp(ic, 0.0f), mixed;
            imp[c] = 1.0f;
            if (!pcm_mix_float(imp, 1, ic, im, oc, mixed)) continue;
            for (u16 o = 0; o < oc; ++o) m[usize{o} * ic + c] = mixed[o];
        }
        return m;
    }
    if (ic == 1) {
        const int fc = channel_of(om, kFrontCenter);
        if (fc >= 0) {
            m[static_cast<usize>(fc) * ic] = 1.0f;
        } else {
            for (u32 bit : {kFrontLeft, kFrontRight}) {
                const int o = channel_of(om, bit);
                if (o >= 0) m[static_cast<usize>(o) * ic] = 1.0f;
            }
        }
        return m;
    }
    // Speaker to speaker; speakers the output lacks are dropped.
    for (u32 bit = 1; bit != 0 && bit <= 0x20000u; bit <<= 1) {
        const int i = channel_of(im, bit), o = channel_of(om, bit);
        if (i >= 0 && o >= 0) m[static_cast<usize>(o) * ic + static_cast<usize>(i)] = 1.0f;
    }
    return m;
}

void pcm_apply_matrix(std::span<const float> in, u32 frames, u16 in_ch, u16 out_ch, const std::vector<float>& m,
                      std::vector<float>& out) {
    out.reserve(out.size() + usize{frames} * out_ch);
    for (u32 f = 0; f < frames; ++f) {
        const float* src = in.data() + usize{f} * in_ch;
        for (u16 o = 0; o < out_ch; ++o) {
            float acc = 0.0f;
            const float* w = m.data() + usize{o} * in_ch;
            for (u16 c = 0; c < in_ch; ++c) acc += w[c] * src[c];
            out.push_back(acc);
        }
    }
}

}  // namespace vitreo::media::codec
