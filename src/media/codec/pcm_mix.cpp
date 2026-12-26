// SPDX-License-Identifier: LGPL-2.1-only

#include "media/codec/pcm_mix.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vitreo::media::codec {

namespace {

constexpr float kK = 0.70710678f;  // BS.775 -3 dB

// (left, right) weight of each ksmedia.h SPEAKER_* bit, bit 0 upwards.
struct Weight {
    float l, r;
};
constexpr Weight kSpeaker[18] = {
    {1, 0},       // SPEAKER_FRONT_LEFT
    {0, 1},       // SPEAKER_FRONT_RIGHT
    {kK, kK},     // SPEAKER_FRONT_CENTER
    {0, 0},       // SPEAKER_LOW_FREQUENCY (omitted, BS.775)
    {kK, 0},      // SPEAKER_BACK_LEFT
    {0, kK},      // SPEAKER_BACK_RIGHT
    {1, 0},       // SPEAKER_FRONT_LEFT_OF_CENTER
    {0, 1},       // SPEAKER_FRONT_RIGHT_OF_CENTER
    {0.5f, 0.5f}, // SPEAKER_BACK_CENTER
    {kK, 0},      // SPEAKER_SIDE_LEFT
    {0, kK},      // SPEAKER_SIDE_RIGHT
    {0.5f, 0.5f}, // SPEAKER_TOP_CENTER
    {kK, 0},      // SPEAKER_TOP_FRONT_LEFT
    {0.5f, 0.5f}, // SPEAKER_TOP_FRONT_CENTER
    {0, kK},      // SPEAKER_TOP_FRONT_RIGHT
    {kK, 0},      // SPEAKER_TOP_BACK_LEFT
    {0.5f, 0.5f}, // SPEAKER_TOP_BACK_CENTER
    {0, kK},      // SPEAKER_TOP_BACK_RIGHT
};

}  // namespace

bool pcm_mix_float(std::span<const float> in, u32 frames, u16 in_channels, u32 in_mask, u16 out_channels,
                   std::vector<float>& out) {
    if (in_channels == 0 || out_channels == 0 || in.size() < usize{frames} * in_channels) return false;
    out.clear();
    out.reserve(usize{frames} * out_channels);
    if (out_channels == in_channels) {
        out.assign(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(usize{frames} * in_channels));
        return true;
    }
    if (out_channels > 2) return false;
    if (in_channels == 1) {
        // Mono to stereo: the one channel in both.
        for (u32 f = 0; f < frames; ++f)
            for (u16 c = 0; c < out_channels; ++c) out.push_back(in[f]);
        return true;
    }
    // Per input channel (left, right) weights from the speaker mask; a mask
    // that does not describe in_channels speakers is the default order.
    std::vector<Weight> w;
    if (in_mask != 0 && static_cast<u16>(__builtin_popcount(in_mask)) == in_channels) {
        for (u32 bit = 0; bit < 18; ++bit)
            if (in_mask & (1u << bit)) w.push_back(kSpeaker[bit]);
    }
    if (w.size() != in_channels) {
        w.clear();
        if (in_channels == 2) {
            w = {kSpeaker[0], kSpeaker[1]};
        } else {
            // No layout: alternate left / right.
            for (u16 c = 0; c < in_channels; ++c) w.push_back(c % 2 ? Weight{0, 1} : Weight{1, 0});
        }
    }
    float sl = 0, sr = 0;
    for (const Weight& x : w) {
        sl += x.l;
        sr += x.r;
    }
    const float scale = 1.0f / std::max({sl, sr, 1.0f});
    for (u32 f = 0; f < frames; ++f) {
        float l = 0, r = 0;
        for (u16 c = 0; c < in_channels; ++c) {
            const float v = in[usize{f} * in_channels + c];
            l += v * w[c].l;
            r += v * w[c].r;
        }
        l *= scale;
        r *= scale;
        if (out_channels == 2) {
            out.push_back(l);
            out.push_back(r);
        } else {
            out.push_back((l + r) * 0.5f);
        }
    }
    return true;
}

void pcm_from_float(std::span<const float> in, PcmFormat f, std::vector<u8>& out) {
    switch (f) {
        case PcmFormat::F32: {
            const usize at = out.size();
            out.resize(at + in.size() * 4);
            for (usize i = 0; i < in.size(); ++i) {
                const float v = in[i];
                std::memcpy(out.data() + at + i * 4, &v, 4);
            }
            return;
        }
        case PcmFormat::S16:
            for (float v : in) {
                const i16 s = static_cast<i16>(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f));
                out.push_back(static_cast<u8>(s & 0xFF));
                out.push_back(static_cast<u8>((s >> 8) & 0xFF));
            }
            return;
        case PcmFormat::U8:
            for (float v : in) out.push_back(static_cast<u8>(std::lround(std::clamp(v, -1.0f, 1.0f) * 127.0f) + 128));
            return;
    }
}

}  // namespace vitreo::media::codec
