// SPDX-License-Identifier: LGPL-2.1-only

/// @file evr_compose.cpp
/// @brief EVR picture geometry and composition (see evr_compose.hpp).

#include "winapi/media/evr/evr_compose.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <vector>

namespace vitreo::winapi::inline evr {

namespace {

/// The non-linear stretch's centre slope (source fraction per destination
/// fraction): the dest / picture aspect ratio, limited to 1.5 where the
/// outer quadratic would stop being monotonic.
float nonlinear_slope(float dest_ar, float picture_ar) {
    const float k = picture_ar > 0 ? dest_ar / picture_ar : 1.0f;
    return std::clamp(k, 0.0f, 1.5f);
}

/// Destination fraction @p u (0..1 across the video) to source fraction.
float nonlinear_map(float u, float k) {
    const auto left = [k](float x) {
        const float a = 4.5f * (k - 1.0f);
        const float b = 3.0f - 2.0f * k;
        return a * x * x + b * x;
    };
    if (u < 1.0f / 3.0f) return left(u);
    if (u > 2.0f / 3.0f) return 1.0f - left(1.0f - u);
    return 0.5f + k * (u - 0.5f);
}

} // namespace

EvrLayout evr_layout(i32 native_w, i32 native_h, u32 par_n, u32 par_d, const EvrNormRect& src, const EvrRect& dest,
                     u32 ar_mode) {
    EvrLayout lay;
    lay.dest = dest;
    lay.video = dest;
    if (par_n == 0 || par_d == 0) par_n = par_d = 1;
    const double sw = static_cast<double>(native_w) * (static_cast<double>(src.r) - src.l);
    const double sh = static_cast<double>(native_h) * (static_cast<double>(src.b) - src.t);
    if (sw <= 0 || sh <= 0 || dest.empty()) {
        lay.picture_ar = 1;
        return lay;
    }
    const double par = static_cast<double>(par_n) / static_cast<double>(par_d);
    lay.picture_ar = static_cast<float>(sw * par / sh);
    const double dw = dest.width(), dh = dest.height();
    const double dest_ar = dw / dh;
    if ((ar_mode & (kMFVideoARMode_PreservePicture | kMFVideoARMode_PreservePixel)) != 0) {
        // Letterbox or pillarbox, centred (Learn MFVideoARMode_PreservePicture).
        i32 vw = dest.width(), vh = dest.height();
        if (dest_ar > lay.picture_ar) vw = static_cast<i32>(std::lround(dh * lay.picture_ar));
        else vh = static_cast<i32>(std::lround(dw / lay.picture_ar));
        vw = std::clamp(vw, 1, dest.width());
        vh = std::clamp(vh, 1, dest.height());
        lay.video.l = dest.l + (dest.width() - vw) / 2;
        lay.video.t = dest.t + (dest.height() - vh) / 2;
        lay.video.r = lay.video.l + vw;
        lay.video.b = lay.video.t + vh;
    } else if ((ar_mode & kMFVideoARMode_NonLinearStretch) != 0) {
        lay.nonlinear = std::fabs(dest_ar - lay.picture_ar) > 1e-3;
    }
    return lay;
}

void evr_compose(const u8* rgb32, i32 w, i32 h, i32 stride, const EvrNormRect& src, const EvrLayout& lay, u32 border,
                 std::vector<u8>& out_rgba, i32& out_w, i32& out_h) {
    out_w = std::max(0, lay.dest.width());
    out_h = std::max(0, lay.dest.height());
    out_rgba.assign(static_cast<usize>(out_w) * static_cast<usize>(out_h) * 4u, 0);
    if (out_w == 0 || out_h == 0) return;
    // COLORREF 0x00bbggrr.
    const u8 br = static_cast<u8>(border & 0xFFu), bg = static_cast<u8>((border >> 8) & 0xFFu),
             bb = static_cast<u8>((border >> 16) & 0xFFu);
    for (usize i = 0; i < out_rgba.size(); i += 4) {
        out_rgba[i] = br;
        out_rgba[i + 1] = bg;
        out_rgba[i + 2] = bb;
        out_rgba[i + 3] = 255;
    }
    if (!rgb32 || w <= 0 || h <= 0 || lay.video.empty()) return;
    const float sx0 = src.l * static_cast<float>(w), sx1 = src.r * static_cast<float>(w);
    const float sy0 = src.t * static_cast<float>(h), sy1 = src.b * static_cast<float>(h);
    const i32 vw = lay.video.width(), vh = lay.video.height();
    const float k = lay.nonlinear ? nonlinear_slope(static_cast<float>(vw) / static_cast<float>(vh), lay.picture_ar)
                                  : 1.0f;
    // Per-column source x (pixel centres).
    std::vector<float> col(static_cast<usize>(vw));
    for (i32 x = 0; x < vw; ++x) {
        float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(vw);
        if (lay.nonlinear) u = nonlinear_map(u, k);
        col[static_cast<usize>(x)] = sx0 + u * (sx1 - sx0) - 0.5f;
    }
    // Sampling stays inside the source rectangle (no bleeding from the
    // pixels around a cropped picture).
    const i32 xmin = std::clamp(static_cast<i32>(std::floor(sx0)), 0, w - 1);
    const i32 xmax = std::clamp(static_cast<i32>(std::ceil(sx1)) - 1, xmin, w - 1);
    const i32 ymin = std::clamp(static_cast<i32>(std::floor(sy0)), 0, h - 1);
    const i32 ymax = std::clamp(static_cast<i32>(std::ceil(sy1)) - 1, ymin, h - 1);
    const auto texel = [&](i32 x, i32 y, i32 c) -> float {
        x = std::clamp(x, xmin, xmax);
        y = std::clamp(y, ymin, ymax);
        return static_cast<float>(rgb32[static_cast<usize>(y) * static_cast<usize>(stride) + static_cast<usize>(x) * 4u +
                                        static_cast<usize>(c)]);
    };
    for (i32 y = 0; y < vh; ++y) {
        const i32 oy = lay.video.t - lay.dest.t + y;
        if (oy < 0 || oy >= out_h) continue;
        const float fy = sy0 + (static_cast<float>(y) + 0.5f) / static_cast<float>(vh) * (sy1 - sy0) - 0.5f;
        const i32 y0 = static_cast<i32>(std::floor(fy));
        const float ty = fy - static_cast<float>(y0);
        for (i32 x = 0; x < vw; ++x) {
            const i32 ox = lay.video.l - lay.dest.l + x;
            if (ox < 0 || ox >= out_w) continue;
            const float fx = col[static_cast<usize>(x)];
            const i32 x0 = static_cast<i32>(std::floor(fx));
            const float tx = fx - static_cast<float>(x0);
            u8* o = &out_rgba[(static_cast<usize>(oy) * static_cast<usize>(out_w) + static_cast<usize>(ox)) * 4u];
            // RGB32 is B, G, R, X; the output is R, G, B, A.
            for (i32 c = 0; c < 3; ++c) {
                const float top = texel(x0, y0, c) * (1 - tx) + texel(x0 + 1, y0, c) * tx;
                const float bot = texel(x0, y0 + 1, c) * (1 - tx) + texel(x0 + 1, y0 + 1, c) * tx;
                const float v = top * (1 - ty) + bot * ty;
                o[2 - c] = static_cast<u8>(std::clamp(std::lround(v), 0L, 255L));
            }
            o[3] = 255;
        }
    }
}

bool evr_map_position(const EvrLayout& lay, const EvrNormRect& src, float x_out, float y_out, float& x_in,
                      float& y_in) {
    if (lay.video.empty() || lay.dest.empty()) return false;
    const float px = static_cast<float>(lay.dest.l) + x_out * static_cast<float>(lay.dest.width());
    const float py = static_cast<float>(lay.dest.t) + y_out * static_cast<float>(lay.dest.height());
    float u = (px - static_cast<float>(lay.video.l)) / static_cast<float>(lay.video.width());
    const float v = (py - static_cast<float>(lay.video.t)) / static_cast<float>(lay.video.height());
    if (lay.nonlinear) {
        const float k = nonlinear_slope(static_cast<float>(lay.video.width()) / static_cast<float>(lay.video.height()),
                                        lay.picture_ar);
        u = (u >= 0.0f && u <= 1.0f) ? nonlinear_map(u, k) : (u < 0.0f ? u * (3.0f - 2.0f * k) : 1.0f + (u - 1.0f) * (3.0f - 2.0f * k));
    }
    x_in = src.l + u * (src.r - src.l);
    y_in = src.t + v * (src.b - src.t);
    return true;
}

namespace {

inline usize pix(i32 w, i32 x, i32 y) { return (static_cast<usize>(y) * static_cast<usize>(w) + static_cast<usize>(x)) * 4; }
// BT.601 luma of a B, G, R pixel, 0..255.
inline double luma(const u8* q) { return 0.299 * q[2] + 0.587 * q[1] + 0.114 * q[0]; }

} // namespace

void evr_deinterlace(std::vector<u8>& px, i32 w, i32 h, u32 technique, bool bottom_first) {
    if (w <= 0 || h < 2 || px.size() < static_cast<usize>(w) * static_cast<usize>(h) * 4) return;
    if (technique != kDXVA2_DeinterlaceTech_BOBLineReplicate && technique != kDXVA2_DeinterlaceTech_BOBVerticalStretch &&
        technique != kDXVA2_DeinterlaceTech_PixelAdaptive)
        return;
    // Combing threshold for PixelAdaptive (8-bit luma): a second-field pixel
    // further than this outside the range of the kept lines around it moved.
    constexpr double kMotion = 16.0;
    const std::vector<u8> src = px;
    for (i32 y = bottom_first ? 0 : 1; y < h; y += 2) {
        // The kept field's lines above and below (an edge row uses its one
        // neighbour for both).
        i32 ya = y - 1, yb = y + 1;
        if (ya < 0) ya = yb;
        if (yb >= h) yb = ya;
        for (i32 x = 0; x < w; ++x) {
            u8* d = px.data() + pix(w, x, y);
            const u8* a = src.data() + pix(w, x, ya);
            const u8* b = src.data() + pix(w, x, yb);
            const u8* woven = src.data() + pix(w, x, y);
            if (technique == kDXVA2_DeinterlaceTech_BOBLineReplicate) {
                const u8* above = y > 0 ? a : b;
                for (int c = 0; c < 3; ++c) d[c] = above[c];
                continue;
            }
            if (technique == kDXVA2_DeinterlaceTech_PixelAdaptive) {
                const double la = luma(a), lb = luma(b), lw = luma(woven);
                if (lw >= std::min(la, lb) - kMotion && lw <= std::max(la, lb) + kMotion) continue;  // still: weave
            }
            for (int c = 0; c < 3; ++c) d[c] = static_cast<u8>((a[c] + b[c] + 1) / 2);
        }
    }
}

void evr_noise_filter(std::vector<u8>& px, i32 w, i32 h, double luma_level, double chroma_level) {
    luma_level = std::clamp(luma_level, 0.0, 1.0);
    chroma_level = std::clamp(chroma_level, 0.0, 1.0);
    if ((luma_level == 0.0 && chroma_level == 0.0) || w <= 0 || h <= 0 ||
        px.size() < static_cast<usize>(w) * static_cast<usize>(h) * 4)
        return;
    // Neighbours further than this in luma are across an edge (8-bit).
    constexpr double kEdge = 20.0;
    struct Ycc {
        double y, cb, cr;
    };
    const usize n = static_cast<usize>(w) * static_cast<usize>(h);
    std::vector<Ycc> f(n);
    for (usize i = 0; i < n; ++i) {
        const u8* q = px.data() + i * 4;
        const double r = q[2], g = q[1], b = q[0];
        f[i] = {0.299 * r + 0.587 * g + 0.114 * b, -0.168736 * r - 0.331264 * g + 0.5 * b, 0.5 * r - 0.418688 * g - 0.081312 * b};
    }
    auto clamp8 = [](double v) { return static_cast<u8>(std::clamp(std::lround(v), 0l, 255l)); };
    for (i32 y = 0; y < h; ++y)
        for (i32 x = 0; x < w; ++x) {
            const Ycc& c = f[static_cast<usize>(y) * static_cast<usize>(w) + static_cast<usize>(x)];
            double sy = 0, scb = 0, scr = 0;
            int count = 0;
            for (i32 dy = -1; dy <= 1; ++dy)
                for (i32 dx = -1; dx <= 1; ++dx) {
                    const i32 xx = x + dx, yy = y + dy;
                    if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
                    const Ycc& o = f[static_cast<usize>(yy) * static_cast<usize>(w) + static_cast<usize>(xx)];
                    if (std::abs(o.y - c.y) > kEdge) continue;
                    sy += o.y;
                    scb += o.cb;
                    scr += o.cr;
                    ++count;
                }
            const double dY = luma_level * (sy / count - c.y);
            const double dCb = chroma_level * (scb / count - c.cb);
            const double dCr = chroma_level * (scr / count - c.cr);
            if (dY == 0.0 && dCb == 0.0 && dCr == 0.0) continue;
            // The change back to R'G'B' (inverse BT.601), added to the pixel.
            u8* q = px.data() + pix(w, x, y);
            q[2] = clamp8(q[2] + dY + 1.402 * dCr);
            q[1] = clamp8(q[1] + dY - 0.344136 * dCb - 0.714136 * dCr);
            q[0] = clamp8(q[0] + dY + 1.772 * dCb);
        }
}

} // namespace vitreo::winapi::evr
