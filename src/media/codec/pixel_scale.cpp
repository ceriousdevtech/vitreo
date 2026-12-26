// SPDX-License-Identifier: LGPL-2.1-only

#include "media/codec/pixel_scale.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace vitreo::media {

namespace {

constexpr double kPi = 3.14159265358979323846;

double lanczos3(double x) {
    x = std::fabs(x);
    if (x < 1e-9) return 1.0;
    if (x >= 3.0) return 0.0;
    const double px = kPi * x;
    return 3.0 * std::sin(px) * std::sin(px / 3.0) / (px * px);
}

struct Taps {
    std::vector<u32> first;   ///< first input index per output
    std::vector<u32> count;   ///< taps per output
    std::vector<float> w;     ///< count[i] weights per output, at i * stride
    u32 stride = 0;
};

Taps make_taps(u32 in, u32 out) {
    Taps t;
    const double scale = static_cast<double>(in) / out;
    const double support = 3.0 * std::max(1.0, scale);
    const double fscale = std::max(1.0, scale);
    t.stride = static_cast<u32>(std::ceil(support) * 2 + 2);
    t.first.resize(out);
    t.count.resize(out);
    t.w.assign(static_cast<usize>(out) * t.stride, 0.0f);
    std::vector<double> tmp(t.stride);
    for (u32 o = 0; o < out; ++o) {
        const double c = (o + 0.5) * scale - 0.5;
        i64 lo = static_cast<i64>(std::floor(c - support)) + 1;
        i64 hi = static_cast<i64>(std::ceil(c + support)) - 1;
        if (hi - lo + 1 > static_cast<i64>(t.stride)) hi = lo + t.stride - 1;
        // Taps outside the picture fold onto the edge sample, so the window
        // is gathered per input index after clamping.
        const i64 clo = std::clamp<i64>(lo, 0, in - 1), chi = std::clamp<i64>(hi, 0, in - 1);
        const u32 n = static_cast<u32>(chi - clo + 1);
        std::fill(tmp.begin(), tmp.end(), 0.0);
        double sum = 0;
        for (i64 i = lo; i <= hi; ++i) {
            const double wv = lanczos3((i - c) / fscale);
            const i64 ci = std::clamp<i64>(i, 0, in - 1);
            tmp[static_cast<usize>(ci - clo)] += wv;
            sum += wv;
        }
        t.first[o] = static_cast<u32>(clo);
        t.count[o] = n;
        for (u32 k = 0; k < n; ++k) t.w[static_cast<usize>(o) * t.stride + k] = static_cast<float>(tmp[k] / sum);
    }
    return t;
}

}  // namespace

void lanczos3_scale(const float* src, u32 sw, u32 sh, float* dst, u32 dw, u32 dh) {
    if (sw == dw && sh == dh) {
        std::memcpy(dst, src, sizeof(float) * sw * sh);
        return;
    }
    const Taps th = make_taps(sw, dw), tv = make_taps(sh, dh);
    std::vector<float> mid(static_cast<usize>(dw) * sh);
    for (u32 y = 0; y < sh; ++y) {
        const float* row = src + static_cast<usize>(y) * sw;
        float* o = mid.data() + static_cast<usize>(y) * dw;
        for (u32 x = 0; x < dw; ++x) {
            const float* w = th.w.data() + static_cast<usize>(x) * th.stride;
            const float* s = row + th.first[x];
            float acc = 0;
            for (u32 k = 0; k < th.count[x]; ++k) acc += w[k] * s[k];
            o[x] = acc;
        }
    }
    for (u32 y = 0; y < dh; ++y) {
        const float* w = tv.w.data() + static_cast<usize>(y) * tv.stride;
        float* o = dst + static_cast<usize>(y) * dw;
        std::fill(o, o + dw, 0.0f);
        for (u32 k = 0; k < tv.count[y]; ++k) {
            const float* s = mid.data() + static_cast<usize>(tv.first[y] + k) * dw;
            const float wk = w[k];
            for (u32 x = 0; x < dw; ++x) o[x] += wk * s[x];
        }
    }
}

}  // namespace vitreo::media
