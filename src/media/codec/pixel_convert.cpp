// SPDX-License-Identifier: LGPL-2.1-only

#include "media/codec/pixel_convert.hpp"

#include "media/codec/pixel_scale.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vitreo::media {

namespace {

using F = PixelFormat;

// ---- little-endian access --------------------------------------------------

u16 rd16(const u8* p) { return static_cast<u16>(p[0] | (p[1] << 8)); }
u32 rd32(const u8* p) { return static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8) | (static_cast<u32>(p[2]) << 16) |
                                   (static_cast<u32>(p[3]) << 24); }
void wr16(u8* p, u32 v) {
    p[0] = static_cast<u8>(v);
    p[1] = static_cast<u8>(v >> 8);
}
void wr32(u8* p, u32 v) {
    p[0] = static_cast<u8>(v);
    p[1] = static_cast<u8>(v >> 8);
    p[2] = static_cast<u8>(v >> 16);
    p[3] = static_cast<u8>(v >> 24);
}

// ---- IEEE 754 binary16 -----------------------------------------------------

float half_to_float(u16 h) {
    const u32 s = (h >> 15) & 1, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    float v;
    if (e == 0) v = std::ldexp(static_cast<float>(m), -24);
    else if (e == 31) v = m ? NAN : INFINITY;
    else v = std::ldexp(static_cast<float>(m | 0x400), static_cast<int>(e) - 25);
    return s ? -v : v;
}

u16 float_to_half(float f) {
    // Inputs are clamped to 0..1 by the caller; round to nearest even.
    if (!(f > 0.0f)) return 0;
    if (f >= 65504.0f) return 0x7BFF;
    int ex = 0;
    const float mant = std::frexp(f, &ex);  // f = mant * 2^ex, mant in [0.5, 1)
    int e = ex - 1 + 15;                    // biased exponent of 1.xxx * 2^(ex-1)
    if (e <= 0) {
        // Subnormal: value / 2^-24.
        const float q = std::nearbyint(std::ldexp(f, 24));
        return static_cast<u16>(q);
    }
    float m = std::nearbyint((mant * 2.0f - 1.0f) * 1024.0f);
    if (m >= 1024.0f) {
        m = 0;
        ++e;
    }
    return static_cast<u16>((e << 10) | static_cast<u32>(m));
}

// ---- quantisation ----------------------------------------------------------

float y_norm(u32 code, u32 bits, bool full) {
    if (full) return static_cast<float>(code) / static_cast<float>((1u << bits) - 1);
    const float s = std::ldexp(1.0f, static_cast<int>(bits) - 8);
    return (static_cast<float>(code) / s - 16.0f) / 219.0f;
}
float c_norm(u32 code, u32 bits, bool full) {
    if (full) return (static_cast<float>(code) - static_cast<float>(1u << (bits - 1))) / static_cast<float>((1u << bits) - 1);
    const float s = std::ldexp(1.0f, static_cast<int>(bits) - 8);
    return (static_cast<float>(code) / s - 128.0f) / 224.0f;
}
u32 clamp_code(float v, u32 bits) {
    const float mx = static_cast<float>((1u << bits) - 1);
    const float r = std::nearbyint(v);
    return static_cast<u32>(r < 0 ? 0 : (r > mx ? mx : r));
}
u32 y_code(float y, u32 bits, bool full) {
    if (full) return clamp_code(y * static_cast<float>((1u << bits) - 1), bits);
    return clamp_code((219.0f * y + 16.0f) * std::ldexp(1.0f, static_cast<int>(bits) - 8), bits);
}
u32 c_code(float c, u32 bits, bool full) {
    if (full) return clamp_code(c * static_cast<float>((1u << bits) - 1) + static_cast<float>(1u << (bits - 1)), bits);
    return clamp_code((224.0f * c + 128.0f) * std::ldexp(1.0f, static_cast<int>(bits) - 8), bits);
}
float u_norm(u32 code, u32 bits) { return static_cast<float>(code) / static_cast<float>((1u << bits) - 1); }
u32 u_code(float v, u32 bits) { return clamp_code(v * static_cast<float>((1u << bits) - 1), bits); }

// ---- chroma positions ------------------------------------------------------

bool h_cosited(u32 siting) { return siting == 0 || (siting & 0x4) != 0; }
bool v_cosited(u32 siting) { return siting != 0 && (siting & 0x2) != 0; }

/// Position of luma sample x in chroma sample units.
double chroma_pos(u32 x, u32 div, bool cosited) {
    return cosited ? static_cast<double>(x) / div : (x + 0.5) / div - 0.5;
}
/// Centre of chroma sample j in luma sample units.
double chroma_centre(u32 j, u32 div, bool cosited) {
    return cosited ? static_cast<double>(j) * div : static_cast<double>(j) * div + (div - 1) / 2.0;
}

/// Up-samples one line (n chroma samples) to m luma positions.
template <class Get, class Put>
void up_line(u32 n, u32 m, u32 div, bool cosited, Get get, Put put) {
    for (u32 x = 0; x < m; ++x) {
        const double p = chroma_pos(x, div, cosited);
        i64 i0 = static_cast<i64>(std::floor(p));
        const double fr = p - static_cast<double>(i0);
        const i64 a = std::clamp<i64>(i0, 0, n - 1), b = std::clamp<i64>(i0 + 1, 0, n - 1);
        put(x, get(static_cast<u32>(a)) * (1.0 - fr) + get(static_cast<u32>(b)) * fr);
    }
}

/// Down-samples one line (m luma positions) to n chroma samples.
template <class Get, class Put>
void down_line(u32 m, u32 n, u32 div, bool cosited, Get get, Put put) {
    for (u32 j = 0; j < n; ++j) {
        const double c = chroma_centre(j, div, cosited);
        const i64 lo = static_cast<i64>(std::ceil(c - div + 1e-9)), hi = static_cast<i64>(std::floor(c + div - 1e-9));
        double acc = 0, wsum = 0;
        for (i64 i = lo; i <= hi; ++i) {
            if (i < 0 || i >= static_cast<i64>(m)) continue;
            const double wv = 1.0 - std::fabs(static_cast<double>(i) - c) / div;
            if (wv <= 0) continue;
            acc += wv * get(static_cast<u32>(i));
            wsum += wv;
        }
        put(j, wsum > 0 ? acc / wsum : 0.0);
    }
}

/// Rows of field `parity` (0 even, 1 odd) among `rows` rows.
u32 field_rows(u32 rows, u32 parity) { return (rows + (parity == 0 ? 1 : 0)) / 2; }

/// Vertical resampling of a plane of `width` columns from `rin` rows to
/// `rout` rows (up when rout > rin), per field when interlaced.
void resample_v(const std::vector<float>& src, u32 width, u32 rin, std::vector<float>& dst, u32 rout, u32 div,
                bool cosited, bool interlaced, bool up) {
    dst.assign(static_cast<usize>(width) * rout, 0.0f);
    const u32 fields = interlaced && rin > 1 && rout > 1 ? 2 : 1;
    for (u32 fld = 0; fld < fields; ++fld) {
        const u32 nin = fields == 1 ? rin : field_rows(rin, fld);
        const u32 nout = fields == 1 ? rout : field_rows(rout, fld);
        auto in_row = [&](u32 r) { return fields == 1 ? r : r * 2 + fld; };
        for (u32 x = 0; x < width; ++x) {
            auto get = [&](u32 r) { return static_cast<double>(src[static_cast<usize>(in_row(r)) * width + x]); };
            auto put = [&](u32 r, double v) { dst[static_cast<usize>(in_row(r)) * width + x] = static_cast<float>(v); };
            if (up) up_line(nin, nout, div, cosited, get, put);
            else down_line(nin, nout, div, cosited, get, put);
        }
    }
}

void upsample_plane(const std::vector<float>& c, u32 cw, u32 ch, std::vector<float>& out, u32 w, u32 h, u32 dx,
                    u32 dy, u32 siting, bool interlaced) {
    std::vector<float> mid(static_cast<usize>(w) * ch);
    if (dx == 1) {
        mid = c;
    } else {
        for (u32 y = 0; y < ch; ++y) {
            const float* s = c.data() + static_cast<usize>(y) * cw;
            float* d = mid.data() + static_cast<usize>(y) * w;
            up_line(cw, w, dx, h_cosited(siting), [&](u32 i) { return static_cast<double>(s[i]); },
                    [&](u32 i, double v) { d[i] = static_cast<float>(v); });
        }
    }
    if (dy == 1) {
        out = std::move(mid);
        return;
    }
    resample_v(mid, w, ch, out, h, dy, v_cosited(siting), interlaced, true);
}

void downsample_plane(const std::vector<float>& c, u32 w, u32 h, std::vector<float>& out, u32 cw, u32 ch, u32 dx,
                      u32 dy, u32 siting, bool interlaced) {
    std::vector<float> mid(static_cast<usize>(cw) * h);
    if (dx == 1) {
        mid = c;
    } else {
        for (u32 y = 0; y < h; ++y) {
            const float* s = c.data() + static_cast<usize>(y) * w;
            float* d = mid.data() + static_cast<usize>(y) * cw;
            down_line(w, cw, dx, h_cosited(siting), [&](u32 i) { return static_cast<double>(s[i]); },
                      [&](u32 i, double v) { d[i] = static_cast<float>(v); });
        }
    }
    if (dy == 1) {
        out = std::move(mid);
        return;
    }
    resample_v(mid, cw, h, out, ch, dy, v_cosited(siting), interlaced, false);
}

// ---- native frames (chroma at its own resolution) -------------------------

struct Native {
    PlanarFrame f;  ///< c[1], c[2] are cw x ch for YUV formats
    u32 cw = 0, ch = 0, dx = 1, dy = 1;
};

u32 ceil_div(u32 a, u32 b) { return (a + b - 1) / b; }

const u8* row_of(const PixelImage& im, u32 p, u32 y) { return im.plane[p] + static_cast<i64>(y) * im.pitch[p]; }
u8* row_of_w(const PixelImage& im, u32 p, u32 y) { return im.plane[p] + static_cast<i64>(y) * im.pitch[p]; }

bool planes_present(const PixelImage& im) {
    if (im.format >= F::Count || im.width == 0 || im.height == 0) return false;
    const auto& info = pixel_format_info(im.format);
    for (u32 p = 0; p < info.planes; ++p)
        if (im.plane[p] == nullptr) return false;
    return true;
}

void palette_rgb(u32 e, float& r, float& g, float& b) {
    b = static_cast<float>(e & 0xFF) / 255.0f;
    g = static_cast<float>((e >> 8) & 0xFF) / 255.0f;
    r = static_cast<float>((e >> 16) & 0xFF) / 255.0f;
}

bool unpack_native(const PixelImage& in, const ColorSpec& spec, const PixelPalette* palette, Native& n) {
    if (!planes_present(in)) return false;
    const F fmt = in.format;
    const auto& info = pixel_format_info(fmt);
    const u32 w = in.width, h = in.height;
    if (info.palette && palette == nullptr) return false;
    n.dx = info.yuv ? info.chroma_div_x : 1;
    n.dy = info.yuv ? info.chroma_div_y : 1;
    n.cw = ceil_div(w, n.dx);
    n.ch = ceil_div(h, n.dy);
    PlanarFrame& f = n.f;
    f.width = w;
    f.height = h;
    f.rgb = !info.yuv;
    f.c[0].assign(static_cast<usize>(w) * h, 0.0f);
    f.c[1].assign(static_cast<usize>(n.cw) * n.ch, 0.0f);
    f.c[2].assign(static_cast<usize>(n.cw) * n.ch, 0.0f);
    f.c[3].assign(static_cast<usize>(w) * h, 1.0f);
    float* Y = f.c[0].data();
    float* U = f.c[1].data();
    float* V = f.c[2].data();
    float* A = f.c[3].data();
    const bool full = spec.full_range;
    const usize cw = n.cw;
    auto yat = [&](u32 x, u32 y) -> float& { return Y[static_cast<usize>(y) * w + x]; };
    auto aat = [&](u32 x, u32 y) -> float& { return A[static_cast<usize>(y) * w + x]; };
    auto uat = [&](u32 x, u32 y) -> float& { return U[static_cast<usize>(y) * cw + x]; };
    auto vat = [&](u32 x, u32 y) -> float& { return V[static_cast<usize>(y) * cw + x]; };
    switch (fmt) {
        case F::NV12: case F::NV21: case F::NV11: case F::P208: case F::P010: case F::P016: {
            const bool wide = fmt == F::P010 || fmt == F::P016;
            const u32 bits = info.bits, shift = fmt == F::P010 ? 6 : 0;
            for (u32 y = 0; y < h; ++y) {
                const u8* r = row_of(in, 0, y);
                for (u32 x = 0; x < w; ++x)
                    yat(x, y) = y_norm(wide ? (rd16(r + 2 * x) >> shift) : r[x], bits, full);
            }
            const bool vu = fmt == F::NV21;
            for (u32 y = 0; y < n.ch; ++y) {
                const u8* r = row_of(in, 1, y);
                for (u32 x = 0; x < n.cw; ++x) {
                    const u32 a = wide ? (rd16(r + 4 * x) >> shift) : r[2 * x];
                    const u32 b = wide ? (rd16(r + 4 * x + 2) >> shift) : r[2 * x + 1];
                    uat(x, y) = c_norm(vu ? b : a, bits, full);
                    vat(x, y) = c_norm(vu ? a : b, bits, full);
                }
            }
            break;
        }
        case F::YV12: case F::I420: case F::IYUV: case F::I422: case F::I444: case F::YVU9: {
            for (u32 y = 0; y < h; ++y) {
                const u8* r = row_of(in, 0, y);
                for (u32 x = 0; x < w; ++x) yat(x, y) = y_norm(r[x], 8, full);
            }
            const bool v_first = fmt == F::YV12 || fmt == F::YVU9;
            for (u32 y = 0; y < n.ch; ++y) {
                const u8* p1 = row_of(in, 1, y);
                const u8* p2 = row_of(in, 2, y);
                for (u32 x = 0; x < n.cw; ++x) {
                    uat(x, y) = c_norm(v_first ? p2[x] : p1[x], 8, full);
                    vat(x, y) = c_norm(v_first ? p1[x] : p2[x], 8, full);
                }
            }
            break;
        }
        case F::YUY2: case F::UYVY: case F::YVYU: case F::Y42T: case F::Y210: case F::Y216: case F::V216: {
            // Component order in each pair (Learn / TN2162): Y0 U Y1 V (YUY2, Y210, Y216), U Y0 V Y1
            // (UYVY, Y42T), Y0 V Y1 U (YVYU), Cb Y0 Cr Y1 (v216).
            int iy0 = 0, iu = 1, iy1 = 2, iv = 3;
            if (fmt == F::UYVY || fmt == F::Y42T || fmt == F::V216) iu = 0, iy0 = 1, iv = 2, iy1 = 3;
            if (fmt == F::YVYU) iv = 1, iu = 3;
            const bool wide = fmt == F::Y210 || fmt == F::Y216 || fmt == F::V216;
            const u32 bits = info.bits, shift = fmt == F::Y210 ? 6 : 0, bpc = wide ? 2 : 1;
            for (u32 y = 0; y < h; ++y) {
                const u8* r = row_of(in, 0, y);
                for (u32 px = 0; px < n.cw; ++px) {
                    const u8* q = r + static_cast<usize>(px) * 4 * bpc;
                    auto comp = [&](int i) -> u32 { return wide ? (rd16(q + 2 * i) >> shift) : q[i]; };
                    const u32 y0 = comp(iy0), y1 = comp(iy1);
                    yat(2 * px, y) = y_norm(y0, bits, full);
                    if (fmt == F::Y42T) aat(2 * px, y) = (y0 & 1) ? 1.0f : 0.0f;
                    if (2 * px + 1 < w) {
                        yat(2 * px + 1, y) = y_norm(y1, bits, full);
                        if (fmt == F::Y42T) aat(2 * px + 1, y) = (y1 & 1) ? 1.0f : 0.0f;
                    }
                    uat(px, y) = c_norm(comp(iu), bits, full);
                    vat(px, y) = c_norm(comp(iv), bits, full);
                }
            }
            break;
        }
        case F::Y41P: case F::Y41T: {
            // Learn Y41P: 8 pixels in 12 bytes, U0 Y0 V0 Y1 U4 Y2 V4 Y3 Y4 Y5 Y6 Y7.
            static constexpr int kY[8] = {1, 3, 5, 7, 8, 9, 10, 11};
            for (u32 y = 0; y < h; ++y) {
                const u8* r = row_of(in, 0, y);
                for (u32 blk = 0; blk * 8 < w; ++blk) {
                    const u8* q = r + static_cast<usize>(blk) * 12;
                    for (u32 i = 0; i < 8 && blk * 8 + i < w; ++i) {
                        yat(blk * 8 + i, y) = y_norm(q[kY[i]], 8, full);
                        if (fmt == F::Y41T) aat(blk * 8 + i, y) = (q[kY[i]] & 1) ? 1.0f : 0.0f;
                    }
                    uat(blk * 2, y) = c_norm(q[0], 8, full);
                    vat(blk * 2, y) = c_norm(q[2], 8, full);
                    if (blk * 2 + 1 < n.cw) {
                        uat(blk * 2 + 1, y) = c_norm(q[4], 8, full);
                        vat(blk * 2 + 1, y) = c_norm(q[6], 8, full);
                    }
                }
            }
            break;
        }
        case F::AYUV: case F::Y410: case F::Y416: case F::V410: {
            for (u32 y = 0; y < h; ++y) {
                const u8* r = row_of(in, 0, y);
                for (u32 x = 0; x < w; ++x) {
                    u32 cy = 0, cu = 0, cv = 0;
                    float a = 1.0f;
                    if (fmt == F::AYUV) {
                        const u8* q = r + 4 * x;  // V U Y A
                        cv = q[0], cu = q[1], cy = q[2], a = u_norm(q[3], 8);
                    } else if (fmt == F::Y410) {
                        const u32 d = rd32(r + 4 * x);  // U 0-9, Y 10-19, V 20-29, A 30-31
                        cu = d & 0x3FF, cy = (d >> 10) & 0x3FF, cv = (d >> 20) & 0x3FF, a = u_norm(d >> 30, 2);
                    } else if (fmt == F::Y416) {
                        const u8* q = r + 8 * x;  // U Y V A, 16 bits each
                        cu = rd16(q), cy = rd16(q + 2), cv = rd16(q + 4), a = u_norm(rd16(q + 6), 16);
                    } else {
                        const u32 d = rd32(r + 4 * x);  // Cb 2-11, Y 12-21, Cr 22-31
                        cu = (d >> 2) & 0x3FF, cy = (d >> 12) & 0x3FF, cv = (d >> 22) & 0x3FF;
                    }
                    yat(x, y) = y_norm(cy, info.bits, full);
                    uat(x, y) = c_norm(cu, info.bits, full);
                    vat(x, y) = c_norm(cv, info.bits, full);
                    aat(x, y) = a;
                }
            }
            break;
        }
        case F::L8: case F::L16: case F::D16: {
            for (u32 y = 0; y < h; ++y) {
                const u8* r = row_of(in, 0, y);
                for (u32 x = 0; x < w; ++x) yat(x, y) = fmt == F::L8 ? u_norm(r[x], 8) : u_norm(rd16(r + 2 * x), 16);
            }
            break;  // chroma stays 0 (neutral)
        }
        case F::RGB32: case F::ARGB32: case F::ABGR32: case F::RGB24: case F::RGB555: case F::RGB565: case F::RGB8:
        case F::A2R10G10B10: case F::A16B16G16R16F: {
            for (u32 y = 0; y < h; ++y) {
                const u8* r = row_of(in, 0, y);
                for (u32 x = 0; x < w; ++x) {
                    float R = 0, G = 0, B = 0, a = 1.0f;
                    switch (fmt) {
                        case F::RGB32: case F::ARGB32: {
                            const u8* q = r + 4 * x;  // B G R X/A
                            B = u_norm(q[0], 8), G = u_norm(q[1], 8), R = u_norm(q[2], 8);
                            if (fmt == F::ARGB32) a = u_norm(q[3], 8);
                            break;
                        }
                        case F::ABGR32: {
                            const u8* q = r + 4 * x;  // R G B A
                            R = u_norm(q[0], 8), G = u_norm(q[1], 8), B = u_norm(q[2], 8), a = u_norm(q[3], 8);
                            break;
                        }
                        case F::RGB24: {
                            const u8* q = r + 3 * x;
                            B = u_norm(q[0], 8), G = u_norm(q[1], 8), R = u_norm(q[2], 8);
                            break;
                        }
                        case F::RGB555: {
                            const u32 d = rd16(r + 2 * x);
                            B = u_norm(d & 0x1F, 5), G = u_norm((d >> 5) & 0x1F, 5), R = u_norm((d >> 10) & 0x1F, 5);
                            break;
                        }
                        case F::RGB565: {
                            const u32 d = rd16(r + 2 * x);
                            B = u_norm(d & 0x1F, 5), G = u_norm((d >> 5) & 0x3F, 6), R = u_norm((d >> 11) & 0x1F, 5);
                            break;
                        }
                        case F::RGB8: palette_rgb((*palette)[r[x]], R, G, B); break;
                        case F::A2R10G10B10: {
                            const u32 d = rd32(r + 4 * x);  // R 0-9, G 10-19, B 20-29, A 30-31
                            R = u_norm(d & 0x3FF, 10), G = u_norm((d >> 10) & 0x3FF, 10), B = u_norm((d >> 20) & 0x3FF, 10);
                            a = u_norm(d >> 30, 2);
                            break;
                        }
                        default: {
                            const u8* q = r + 8 * x;  // R G B A halves
                            R = half_to_float(rd16(q)), G = half_to_float(rd16(q + 2)), B = half_to_float(rd16(q + 4));
                            a = half_to_float(rd16(q + 6));
                            break;
                        }
                    }
                    const usize i = static_cast<usize>(y) * w + x;
                    Y[i] = R, U[i] = G, V[i] = B, A[i] = a;
                }
            }
            break;
        }
        case F::Count: return false;
    }
    return true;
}

bool pack_native(const Native& n, const ColorSpec& spec, const PixelPalette* palette, const PixelImage& out) {
    if (!planes_present(out)) return false;
    const F fmt = out.format;
    const auto& info = pixel_format_info(fmt);
    const PlanarFrame& f = n.f;
    const u32 w = out.width, h = out.height;
    if (f.width != w || f.height != h || f.rgb == info.yuv) return false;
    if (info.palette && palette == nullptr) return false;
    const float* Y = f.c[0].data();
    const float* U = f.c[1].data();
    const float* V = f.c[2].data();
    const float* A = f.c[3].data();
    const bool full = spec.full_range;
    const usize cw = n.cw;
    auto yv = [&](u32 x, u32 y) { return Y[static_cast<usize>(y) * w + x]; };
    auto av = [&](u32 x, u32 y) { return A[static_cast<usize>(y) * w + x]; };
    auto uv = [&](u32 x, u32 y) { return U[static_cast<usize>(y) * cw + x]; };
    auto vv = [&](u32 x, u32 y) { return V[static_cast<usize>(y) * cw + x]; };
    auto alpha_bit = [](u32 code, float a) { return (code & ~1u) | (a >= 0.5f ? 1u : 0u); };
    switch (fmt) {
        case F::NV12: case F::NV21: case F::NV11: case F::P208: case F::P010: case F::P016: {
            const bool wide = fmt == F::P010 || fmt == F::P016;
            const u32 bits = info.bits, shift = fmt == F::P010 ? 6 : 0;
            for (u32 y = 0; y < h; ++y) {
                u8* r = row_of_w(out, 0, y);
                for (u32 x = 0; x < w; ++x) {
                    const u32 c = y_code(yv(x, y), bits, full);
                    if (wide) wr16(r + 2 * x, c << shift);
                    else r[x] = static_cast<u8>(c);
                }
            }
            const bool vu = fmt == F::NV21;
            for (u32 y = 0; y < n.ch; ++y) {
                u8* r = row_of_w(out, 1, y);
                for (u32 x = 0; x < n.cw; ++x) {
                    const u32 cu = c_code(uv(x, y), bits, full), cv = c_code(vv(x, y), bits, full);
                    const u32 a = vu ? cv : cu, b = vu ? cu : cv;
                    if (wide) {
                        wr16(r + 4 * x, a << shift);
                        wr16(r + 4 * x + 2, b << shift);
                    } else {
                        r[2 * x] = static_cast<u8>(a);
                        r[2 * x + 1] = static_cast<u8>(b);
                    }
                }
            }
            break;
        }
        case F::YV12: case F::I420: case F::IYUV: case F::I422: case F::I444: case F::YVU9: {
            for (u32 y = 0; y < h; ++y) {
                u8* r = row_of_w(out, 0, y);
                for (u32 x = 0; x < w; ++x) r[x] = static_cast<u8>(y_code(yv(x, y), 8, full));
            }
            const bool v_first = fmt == F::YV12 || fmt == F::YVU9;
            for (u32 y = 0; y < n.ch; ++y) {
                u8* p1 = row_of_w(out, 1, y);
                u8* p2 = row_of_w(out, 2, y);
                for (u32 x = 0; x < n.cw; ++x) {
                    const u8 cu = static_cast<u8>(c_code(uv(x, y), 8, full)), cv = static_cast<u8>(c_code(vv(x, y), 8, full));
                    p1[x] = v_first ? cv : cu;
                    p2[x] = v_first ? cu : cv;
                }
            }
            break;
        }
        case F::YUY2: case F::UYVY: case F::YVYU: case F::Y42T: case F::Y210: case F::Y216: case F::V216: {
            int iy0 = 0, iu = 1, iy1 = 2, iv = 3;
            if (fmt == F::UYVY || fmt == F::Y42T || fmt == F::V216) iu = 0, iy0 = 1, iv = 2, iy1 = 3;
            if (fmt == F::YVYU) iv = 1, iu = 3;
            const bool wide = fmt == F::Y210 || fmt == F::Y216 || fmt == F::V216;
            const u32 bits = info.bits, shift = fmt == F::Y210 ? 6 : 0, bpc = wide ? 2 : 1;
            for (u32 y = 0; y < h; ++y) {
                u8* r = row_of_w(out, 0, y);
                for (u32 px = 0; px < n.cw; ++px) {
                    u8* q = r + static_cast<usize>(px) * 4 * bpc;
                    auto put = [&](int i, u32 c) {
                        if (wide) wr16(q + 2 * i, c << shift);
                        else q[i] = static_cast<u8>(c);
                    };
                    const u32 x1 = std::min(2 * px + 1, w - 1);  // odd width: the last pair repeats its pixel
                    u32 y0 = y_code(yv(2 * px, y), bits, full), y1 = y_code(yv(x1, y), bits, full);
                    if (fmt == F::Y42T) y0 = alpha_bit(y0, av(2 * px, y)), y1 = alpha_bit(y1, av(x1, y));
                    put(iy0, y0);
                    put(iy1, y1);
                    put(iu, c_code(uv(px, y), bits, full));
                    put(iv, c_code(vv(px, y), bits, full));
                }
            }
            break;
        }
        case F::Y41P: case F::Y41T: {
            static constexpr int kY[8] = {1, 3, 5, 7, 8, 9, 10, 11};
            for (u32 y = 0; y < h; ++y) {
                u8* r = row_of_w(out, 0, y);
                for (u32 blk = 0; blk * 8 < w; ++blk) {
                    u8* q = r + static_cast<usize>(blk) * 12;
                    for (u32 i = 0; i < 8; ++i) {
                        const u32 x = std::min(blk * 8 + i, w - 1);
                        u32 c = y_code(yv(x, y), 8, full);
                        if (fmt == F::Y41T) c = alpha_bit(c, av(x, y));
                        q[kY[i]] = static_cast<u8>(c);
                    }
                    const u32 c1 = std::min(blk * 2 + 1, n.cw - 1);
                    q[0] = static_cast<u8>(c_code(uv(blk * 2, y), 8, full));
                    q[2] = static_cast<u8>(c_code(vv(blk * 2, y), 8, full));
                    q[4] = static_cast<u8>(c_code(uv(c1, y), 8, full));
                    q[6] = static_cast<u8>(c_code(vv(c1, y), 8, full));
                }
            }
            break;
        }
        case F::AYUV: case F::Y410: case F::Y416: case F::V410: {
            for (u32 y = 0; y < h; ++y) {
                u8* r = row_of_w(out, 0, y);
                for (u32 x = 0; x < w; ++x) {
                    const u32 cy = y_code(yv(x, y), info.bits, full), cu = c_code(uv(x, y), info.bits, full),
                              cv = c_code(vv(x, y), info.bits, full);
                    const float a = av(x, y);
                    if (fmt == F::AYUV) {
                        u8* q = r + 4 * x;
                        q[0] = static_cast<u8>(cv), q[1] = static_cast<u8>(cu), q[2] = static_cast<u8>(cy);
                        q[3] = static_cast<u8>(u_code(a, 8));
                    } else if (fmt == F::Y410) {
                        wr32(r + 4 * x, cu | (cy << 10) | (cv << 20) | (u_code(a, 2) << 30));
                    } else if (fmt == F::Y416) {
                        u8* q = r + 8 * x;
                        wr16(q, cu), wr16(q + 2, cy), wr16(q + 4, cv), wr16(q + 6, u_code(a, 16));
                    } else {
                        wr32(r + 4 * x, (cu << 2) | (cy << 12) | (cv << 22));
                    }
                }
            }
            break;
        }
        case F::L8: case F::L16: case F::D16: {
            for (u32 y = 0; y < h; ++y) {
                u8* r = row_of_w(out, 0, y);
                for (u32 x = 0; x < w; ++x) {
                    if (fmt == F::L8) r[x] = static_cast<u8>(u_code(yv(x, y), 8));
                    else wr16(r + 2 * x, u_code(yv(x, y), 16));
                }
            }
            break;
        }
        case F::RGB32: case F::ARGB32: case F::ABGR32: case F::RGB24: case F::RGB555: case F::RGB565: case F::RGB8:
        case F::A2R10G10B10: case F::A16B16G16R16F: {
            u32 last_key = 0xFFFFFFFFu;
            u8 last_index = 0;
            for (u32 y = 0; y < h; ++y) {
                u8* r = row_of_w(out, 0, y);
                for (u32 x = 0; x < w; ++x) {
                    const usize i = static_cast<usize>(y) * w + x;
                    const float R = Y[i], G = U[i], B = V[i], a = A[i];
                    switch (fmt) {
                        case F::RGB32: case F::ARGB32: {
                            u8* q = r + 4 * x;
                            q[0] = static_cast<u8>(u_code(B, 8)), q[1] = static_cast<u8>(u_code(G, 8)),
                            q[2] = static_cast<u8>(u_code(R, 8));
                            q[3] = fmt == F::ARGB32 ? static_cast<u8>(u_code(a, 8)) : 0xFF;
                            break;
                        }
                        case F::ABGR32: {
                            u8* q = r + 4 * x;
                            q[0] = static_cast<u8>(u_code(R, 8)), q[1] = static_cast<u8>(u_code(G, 8)),
                            q[2] = static_cast<u8>(u_code(B, 8)), q[3] = static_cast<u8>(u_code(a, 8));
                            break;
                        }
                        case F::RGB24: {
                            u8* q = r + 3 * x;
                            q[0] = static_cast<u8>(u_code(B, 8)), q[1] = static_cast<u8>(u_code(G, 8)),
                            q[2] = static_cast<u8>(u_code(R, 8));
                            break;
                        }
                        case F::RGB555: wr16(r + 2 * x, u_code(B, 5) | (u_code(G, 5) << 5) | (u_code(R, 5) << 10)); break;
                        case F::RGB565: wr16(r + 2 * x, u_code(B, 5) | (u_code(G, 6) << 5) | (u_code(R, 5) << 11)); break;
                        case F::RGB8: {
                            const u32 cr = u_code(R, 8), cg = u_code(G, 8), cb = u_code(B, 8);
                            const u32 key = cb | (cg << 8) | (cr << 16);
                            if (key != last_key) {
                                u32 best = 0xFFFFFFFFu;
                                for (u32 e = 0; e < 256; ++e) {
                                    const u32 pe = (*palette)[e];
                                    const i32 db = static_cast<i32>(pe & 0xFF) - static_cast<i32>(cb);
                                    const i32 dg = static_cast<i32>((pe >> 8) & 0xFF) - static_cast<i32>(cg);
                                    const i32 dr = static_cast<i32>((pe >> 16) & 0xFF) - static_cast<i32>(cr);
                                    const u32 d = static_cast<u32>(db * db + dg * dg + dr * dr);
                                    if (d < best) best = d, last_index = static_cast<u8>(e);
                                }
                                last_key = key;
                            }
                            r[x] = last_index;
                            break;
                        }
                        case F::A2R10G10B10:
                            wr32(r + 4 * x, u_code(R, 10) | (u_code(G, 10) << 10) | (u_code(B, 10) << 20) | (u_code(a, 2) << 30));
                            break;
                        default: {
                            u8* q = r + 8 * x;
                            auto cl = [](float v) { return std::clamp(v, 0.0f, 1.0f); };
                            wr16(q, float_to_half(cl(R))), wr16(q + 2, float_to_half(cl(G))),
                                wr16(q + 4, float_to_half(cl(B))), wr16(q + 6, float_to_half(cl(a)));
                            break;
                        }
                    }
                }
            }
            break;
        }
        case F::Count: return false;
    }
    return true;
}

void native_to_444(Native& n, u32 siting, bool interlaced) {
    if (n.f.rgb || (n.dx == 1 && n.dy == 1)) return;
    std::vector<float> u, v;
    upsample_plane(n.f.c[1], n.cw, n.ch, u, n.f.width, n.f.height, n.dx, n.dy, siting, interlaced);
    upsample_plane(n.f.c[2], n.cw, n.ch, v, n.f.width, n.f.height, n.dx, n.dy, siting, interlaced);
    n.f.c[1] = std::move(u);
    n.f.c[2] = std::move(v);
    n.dx = n.dy = 1;
    n.cw = n.f.width;
    n.ch = n.f.height;
}

/// Builds a native frame for format fmt from a 4:4:4 frame.
void native_from_444(const PlanarFrame& f, PixelFormat fmt, u32 siting, bool interlaced, Native& n) {
    const auto& info = pixel_format_info(fmt);
    n.f.width = f.width;
    n.f.height = f.height;
    n.f.rgb = f.rgb;
    n.dx = info.yuv ? info.chroma_div_x : 1;
    n.dy = info.yuv ? info.chroma_div_y : 1;
    n.cw = ceil_div(f.width, n.dx);
    n.ch = ceil_div(f.height, n.dy);
    n.f.c[0] = f.c[0];
    n.f.c[3] = f.c[3];
    if (n.dx == 1 && n.dy == 1) {
        n.f.c[1] = f.c[1];
        n.f.c[2] = f.c[2];
        return;
    }
    downsample_plane(f.c[1], f.width, f.height, n.f.c[1], n.cw, n.ch, n.dx, n.dy, siting, interlaced);
    downsample_plane(f.c[2], f.width, f.height, n.f.c[2], n.cw, n.ch, n.dx, n.dy, siting, interlaced);
}

// ---- matrices --------------------------------------------------------------

void coefficients(ColorSpec::Matrix m, float& kr, float& kb) {
    switch (m) {
        case ColorSpec::Matrix::BT601: kr = 0.299f, kb = 0.114f; return;
        case ColorSpec::Matrix::BT709: kr = 0.2126f, kb = 0.0722f; return;
        case ColorSpec::Matrix::BT2020: kr = 0.2627f, kb = 0.0593f; return;
        case ColorSpec::Matrix::SMPTE240M: kr = 0.212f, kb = 0.087f; return;
    }
    kr = 0.299f, kb = 0.114f;
}

void rgb_to_yuv_px(float r, float g, float b, ColorSpec::Matrix m, float& y, float& cb, float& cr) {
    float kr, kb;
    coefficients(m, kr, kb);
    const float kg = 1.0f - kr - kb;
    y = kr * r + kg * g + kb * b;
    cb = (b - y) / (2.0f * (1.0f - kb));
    cr = (r - y) / (2.0f * (1.0f - kr));
}

// ---- geometry --------------------------------------------------------------

PlanarFrame crop(const PlanarFrame& f, const PixelRect& r) {
    PlanarFrame o;
    o.reset(static_cast<u32>(r.width()), static_cast<u32>(r.height()), f.rgb);
    for (u32 c = 0; c < 4; ++c)
        for (u32 y = 0; y < o.height; ++y)
            std::memcpy(o.c[c].data() + static_cast<usize>(y) * o.width,
                        f.c[c].data() + static_cast<usize>(y + r.top) * f.width + r.left, sizeof(float) * o.width);
    return o;
}

PlanarFrame orient(const PlanarFrame& f, u32 rotation, bool mh, bool mv) {
    const bool swap = rotation == 90 || rotation == 270;
    PlanarFrame o;
    o.reset(swap ? f.height : f.width, swap ? f.width : f.height, f.rgb);
    for (u32 y = 0; y < o.height; ++y) {
        for (u32 x = 0; x < o.width; ++x) {
            // Output (x, y) after the mirror, then undo the clockwise rotation.
            const u32 mx = mh ? o.width - 1 - x : x, my = mv ? o.height - 1 - y : y;
            u32 sx = mx, sy = my;
            switch (rotation) {
                case 90: sx = my, sy = f.height - 1 - mx; break;
                case 180: sx = f.width - 1 - mx, sy = f.height - 1 - my; break;
                case 270: sx = f.width - 1 - my, sy = mx; break;
                default: break;
            }
            for (u32 c = 0; c < 4; ++c)
                o.c[c][static_cast<usize>(y) * o.width + x] = f.c[c][static_cast<usize>(sy) * f.width + sx];
        }
    }
    return o;
}

bool rect_empty(const PixelRect& r) { return r.left == 0 && r.top == 0 && r.right == 0 && r.bottom == 0; }

}  // namespace

void PlanarFrame::reset(u32 w, u32 h, bool is_rgb) {
    width = w;
    height = h;
    rgb = is_rgb;
    for (u32 i = 0; i < 4; ++i) c[i].assign(static_cast<usize>(w) * h, i == 3 ? 1.0f : 0.0f);
}

bool unpack_image(const PixelImage& in, const ColorSpec& spec, const PixelPalette* palette, bool interlaced,
                  PlanarFrame& out) {
    Native n;
    if (!unpack_native(in, spec, palette, n)) return false;
    native_to_444(n, spec.chroma_siting, interlaced);
    out = std::move(n.f);
    return true;
}

bool pack_image(const PlanarFrame& f, const ColorSpec& spec, const PixelPalette* palette, bool interlaced,
                const PixelImage& out) {
    if (out.format >= F::Count) return false;
    Native n;
    native_from_444(f, out.format, spec.chroma_siting, interlaced, n);
    return pack_native(n, spec, palette, out);
}

void frame_to_rgb(PlanarFrame& f, ColorSpec::Matrix m) {
    if (f.rgb) return;
    float kr, kb;
    coefficients(m, kr, kb);
    const float kg = 1.0f - kr - kb;
    const usize n = static_cast<usize>(f.width) * f.height;
    for (usize i = 0; i < n; ++i) {
        const float y = f.c[0][i], cb = f.c[1][i], cr = f.c[2][i];
        const float r = y + 2.0f * (1.0f - kr) * cr;
        const float b = y + 2.0f * (1.0f - kb) * cb;
        const float g = (y - kr * r - kb * b) / kg;
        f.c[0][i] = r, f.c[1][i] = g, f.c[2][i] = b;
    }
    f.rgb = true;
}

void frame_to_yuv(PlanarFrame& f, ColorSpec::Matrix m) {
    if (!f.rgb) return;
    const usize n = static_cast<usize>(f.width) * f.height;
    for (usize i = 0; i < n; ++i) {
        float y, cb, cr;
        rgb_to_yuv_px(f.c[0][i], f.c[1][i], f.c[2][i], m, y, cb, cr);
        f.c[0][i] = y, f.c[1][i] = cb, f.c[2][i] = cr;
    }
    f.rgb = false;
}

bool convert_image_portable(const PixelImage& in, const PixelImage& out, const ConvertParams& p) {
    if (!planes_present(in) || !planes_present(out)) return false;
    if (p.rotation != 0 && p.rotation != 90 && p.rotation != 180 && p.rotation != 270) return false;
    const auto& iinfo = pixel_format_info(in.format);
    const auto& oinfo = pixel_format_info(out.format);
    if ((iinfo.palette && !p.palette_in) || (oinfo.palette && !p.palette_out)) return false;
    const PixelRect src = rect_empty(p.src_rect) ? PixelRect{0, 0, static_cast<i32>(in.width), static_cast<i32>(in.height)}
                                                 : p.src_rect;
    const PixelRect dst = rect_empty(p.dst_rect)
                              ? PixelRect{0, 0, static_cast<i32>(out.width), static_cast<i32>(out.height)}
                              : p.dst_rect;
    if (src.left < 0 || src.top < 0 || src.right > static_cast<i32>(in.width) ||
        src.bottom > static_cast<i32>(in.height) || src.width() <= 0 || src.height() <= 0)
        return false;
    if (dst.width() <= 0 || dst.height() <= 0) return false;

    const bool whole_src = src == PixelRect{0, 0, static_cast<i32>(in.width), static_cast<i32>(in.height)};
    const bool whole_dst = dst == PixelRect{0, 0, static_cast<i32>(out.width), static_cast<i32>(out.height)};
    const bool geometry = !whole_src || !whole_dst || p.rotation != 0 || p.mirror_h || p.mirror_v ||
                          in.width != out.width || in.height != out.height;

    Native n;
    if (!unpack_native(in, p.in, p.palette_in, n)) return false;

    // Same chroma grid, same siting, no geometry, Y'CbCr both sides, one
    // matrix: the chroma samples are re-quantised where they are, never
    // resampled (a copy stays a copy).
    const bool both_yuv = iinfo.yuv && oinfo.yuv;
    const bool luma_only = in.format == F::L8 || in.format == F::L16 || in.format == F::D16 ||
                           out.format == F::L8 || out.format == F::L16 || out.format == F::D16;
    if (!geometry && both_yuv && !luma_only && iinfo.chroma_div_x == oinfo.chroma_div_x &&
        iinfo.chroma_div_y == oinfo.chroma_div_y && p.in.chroma_siting == p.out.chroma_siting &&
        p.in.matrix == p.out.matrix) {
        return pack_native(n, p.out, p.palette_out, out);
    }
    native_to_444(n, p.in.chroma_siting, p.interlaced);
    PlanarFrame f = std::move(n.f);

    if (!oinfo.yuv) {
        frame_to_rgb(f, p.in.matrix);
    } else if (f.rgb) {
        frame_to_yuv(f, p.out.matrix);
    } else if (p.in.matrix != p.out.matrix && !luma_only) {
        frame_to_rgb(f, p.in.matrix);
        frame_to_yuv(f, p.out.matrix);
    }

    if (geometry) {
        if (!whole_src) f = crop(f, src);
        if (p.rotation != 0 || p.mirror_h || p.mirror_v) f = orient(f, p.rotation, p.mirror_h, p.mirror_v);
        const u32 dw = static_cast<u32>(dst.width()), dh = static_cast<u32>(dst.height());
        if (f.width != dw || f.height != dh) {
            PlanarFrame s;
            s.reset(dw, dh, f.rgb);
            for (u32 c = 0; c < 4; ++c) lanczos3_scale(f.c[c].data(), f.width, f.height, s.c[c].data(), dw, dh);
            f = std::move(s);
        }
        // Compose onto the border colour.
        PlanarFrame o;
        o.reset(out.width, out.height, f.rgb);
        float bc[4];
        const float br = static_cast<float>((p.border_argb >> 16) & 0xFF) / 255.0f;
        const float bg = static_cast<float>((p.border_argb >> 8) & 0xFF) / 255.0f;
        const float bb = static_cast<float>(p.border_argb & 0xFF) / 255.0f;
        bc[3] = static_cast<float>(p.border_argb >> 24) / 255.0f;
        if (f.rgb) bc[0] = br, bc[1] = bg, bc[2] = bb;
        else rgb_to_yuv_px(br, bg, bb, p.out.matrix, bc[0], bc[1], bc[2]);
        for (u32 c = 0; c < 4; ++c) std::fill(o.c[c].begin(), o.c[c].end(), bc[c]);
        for (i32 y = std::max(dst.top, 0); y < std::min(dst.bottom, static_cast<i32>(out.height)); ++y) {
            for (i32 x = std::max(dst.left, 0); x < std::min(dst.right, static_cast<i32>(out.width)); ++x) {
                for (u32 c = 0; c < 4; ++c)
                    o.c[c][static_cast<usize>(y) * out.width + x] =
                        f.c[c][static_cast<usize>(y - dst.top) * f.width + (x - dst.left)];
            }
        }
        f = std::move(o);
    }
    if (luma_only && oinfo.yuv) {
        // L8 / L16 / D16 carry luma only; a luma output from RGB went
        // through the output matrix above, from YUV it keeps Y'.
        if (out.format == F::L8 || out.format == F::L16 || out.format == F::D16) {
            std::fill(f.c[1].begin(), f.c[1].end(), 0.0f);
            std::fill(f.c[2].begin(), f.c[2].end(), 0.0f);
        }
    }
    Native o;
    native_from_444(f, out.format, p.out.chroma_siting, p.interlaced, o);
    return pack_native(o, p.out, p.palette_out, out);
}

bool convert_image(const PixelImage& in, const PixelImage& out, const ConvertParams& p) {
#if defined(__APPLE__)
    if (vimage_convert(in, out, p)) return true;
#endif
    return convert_image_portable(in, out, p);
}

void chroma_upsample_u8(const u8* src, u32 cw, u32 ch, i64 src_pitch, u32 src_step, u16* dst, u32 w, u32 h,
                        usize dst_pitch, u32 dst_step, u32 div_x, u32 div_y, u32 siting, bool interlaced) {
    std::vector<float> c(static_cast<usize>(cw) * ch);
    for (u32 y = 0; y < ch; ++y)
        for (u32 x = 0; x < cw; ++x)
            c[static_cast<usize>(y) * cw + x] = src[static_cast<i64>(y) * src_pitch + static_cast<i64>(x) * src_step];
    std::vector<float> o;
    upsample_plane(c, cw, ch, o, w, h, div_x, div_y, siting, interlaced);
    for (u32 y = 0; y < h; ++y)
        for (u32 x = 0; x < w; ++x)
            dst[static_cast<usize>(y) * dst_pitch + static_cast<usize>(x) * dst_step] =
                static_cast<u16>(std::lround(o[static_cast<usize>(y) * w + x] * 256.0f));
}

}  // namespace vitreo::media
