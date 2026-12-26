// SPDX-License-Identifier: LGPL-2.1-only

#include "media/codec/yuv_convert.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace vitreo::media::codec {

namespace {

// Source sample access on an 8-bit scale and a 16-bit (value in the high
// bits) scale.
struct Src {
    Src(const DecodedImage& img, bool w)
        : wide(w), p0(img.plane(0)), p1(img.plane(1)), pitch0(img.pitch(0)), pitch1(img.pitch(1)) {}
    bool wide;
    // Read once: DecodedImage accessors may be host calls (CVPixelBuffer).
    const u8* p0;
    const u8* p1;
    u64 pitch0, pitch1;
    u16 y16(u32 x, u32 r) const {
        const u8* row = p0 + u64{r} * pitch0;
        if (!wide) return static_cast<u16>(row[x] << 8);
        return static_cast<u16>(row[2 * x] | (row[2 * x + 1] << 8));
    }
    // c = 0 Cb, 1 Cr at chroma sample (cx, cr).
    u16 c16(u32 cx, u32 cr, u32 c) const {
        const u8* row = p1 + u64{cr} * pitch1;
        if (!wide) return static_cast<u16>(row[2 * cx + c] << 8);
        return static_cast<u16>(row[4 * cx + 2 * c] | (row[4 * cx + 2 * c + 1] << 8));
    }
    u8 y8(u32 x, u32 r) const { return to8(y16(x, r)); }
    u8 c8(u32 cx, u32 cr, u32 c) const { return to8(c16(cx, cr, c)); }
    u8 to8(u16 v) const {
        if (!wide) return static_cast<u8>(v >> 8);
        // 10-bit value in bits 15..6 to 8 bits, rounded and saturated.
        const u32 ten = v >> 6;
        const u32 r = (ten + 2) >> 2;
        return static_cast<u8>(r > 255 ? 255 : r);
    }
};

void put16(u8* p, u16 v) {
    p[0] = static_cast<u8>(v);
    p[1] = static_cast<u8>(v >> 8);
}

}  // namespace

u64 yuv_min_pitch(YuvTarget t, u32 w) {
    switch (t) {
        case YuvTarget::Nv12:
        case YuvTarget::Yv12:
        case YuvTarget::Iyuv: return w;
        case YuvTarget::Yuy2: return u64{(w + 1) / 2} * 4;
        case YuvTarget::P010: return u64{w} * 2;
        case YuvTarget::Ayuv:
        case YuvTarget::Y410: return u64{w} * 4;
        case YuvTarget::Y210: return u64{(w + 1) / 2} * 8;
    }
    return 0;
}

u64 yuv_image_bytes(YuvTarget t, u64 pitch, u32 h) {
    switch (t) {
        case YuvTarget::Nv12:
        case YuvTarget::P010: return pitch * h + pitch * ((h + 1) / 2);
        case YuvTarget::Yv12:
        case YuvTarget::Iyuv: return pitch * h + 2 * (pitch / 2) * ((h + 1) / 2);
        case YuvTarget::Yuy2:
        case YuvTarget::Ayuv:
        case YuvTarget::Y210:
        case YuvTarget::Y410: return pitch * h;
    }
    return 0;
}

bool yuv_write(const DecodedImage& img, u32 w, u32 h, YuvTarget t, u8* dst, i64 pitch, u32 plane_rows) {
    if (w == 0 || h == 0 || w > img.width() || h > img.height()) return false;
    if (static_cast<u64>(std::llabs(pitch)) < yuv_min_pitch(t, w)) return false;
    if (plane_rows < h) return false;
    const Src s(img, img.bytes_per_sample() == 2);
    const u32 cw = (w + 1) / 2, ch = (h + 1) / 2;
    auto row = [&](u8* base, i64 p, u32 r) { return base + static_cast<i64>(r) * p; };
    switch (t) {
        case YuvTarget::Nv12:
        case YuvTarget::P010: {
            const bool p010 = t == YuvTarget::P010;
            if (!p010 && !s.wide) {  // 8-bit NV12 into NV12: row copies
                for (u32 r = 0; r < h; ++r) std::memcpy(row(dst, pitch, r), s.p0 + u64{r} * s.pitch0, w);
                u8* uv = dst + static_cast<i64>(plane_rows) * pitch;
                for (u32 r = 0; r < ch; ++r) std::memcpy(row(uv, pitch, r), s.p1 + u64{r} * s.pitch1, u64{cw} * 2);
                return true;
            }
            for (u32 r = 0; r < h; ++r) {
                u8* d = row(dst, pitch, r);
                for (u32 x = 0; x < w; ++x) {
                    if (p010) put16(d + 2 * x, static_cast<u16>(s.y16(x, r) & 0xFFC0));
                    else d[x] = s.y8(x, r);
                }
            }
            u8* uv = dst + static_cast<i64>(plane_rows) * pitch;
            for (u32 r = 0; r < ch; ++r) {
                u8* d = row(uv, pitch, r);
                for (u32 x = 0; x < cw; ++x) {
                    if (p010) {
                        put16(d + 4 * x, static_cast<u16>(s.c16(x, r, 0) & 0xFFC0));
                        put16(d + 4 * x + 2, static_cast<u16>(s.c16(x, r, 1) & 0xFFC0));
                    } else {
                        d[2 * x] = s.c8(x, r, 0);
                        d[2 * x + 1] = s.c8(x, r, 1);
                    }
                }
            }
            return true;
        }
        case YuvTarget::Yv12:
        case YuvTarget::Iyuv: {
            for (u32 r = 0; r < h; ++r) {
                u8* d = row(dst, pitch, r);
                for (u32 x = 0; x < w; ++x) d[x] = s.y8(x, r);
            }
            const i64 cp = pitch / 2;
            u8* first = dst + static_cast<i64>(plane_rows) * pitch;
            u8* second = first + static_cast<i64>((plane_rows + 1) / 2) * cp;
            // YV12: V plane first; IYUV / I420: U plane first.
            u8* u_plane = t == YuvTarget::Yv12 ? second : first;
            u8* v_plane = t == YuvTarget::Yv12 ? first : second;
            for (u32 r = 0; r < ch; ++r) {
                u8* du = row(u_plane, cp, r);
                u8* dv = row(v_plane, cp, r);
                for (u32 x = 0; x < cw; ++x) {
                    du[x] = s.c8(x, r, 0);
                    dv[x] = s.c8(x, r, 1);
                }
            }
            return true;
        }
        case YuvTarget::Yuy2:
        case YuvTarget::Y210: {
            const bool y210 = t == YuvTarget::Y210;
            for (u32 r = 0; r < h; ++r) {
                u8* d = row(dst, pitch, r);
                for (u32 x = 0; x < cw; ++x) {
                    const u32 x0 = 2 * x, x1 = std::min(2 * x + 1, w - 1);
                    if (y210) {
                        put16(d + 8 * x, static_cast<u16>(s.y16(x0, r) & 0xFFC0));
                        put16(d + 8 * x + 2, static_cast<u16>(s.c16(x, r / 2, 0) & 0xFFC0));
                        put16(d + 8 * x + 4, static_cast<u16>(s.y16(x1, r) & 0xFFC0));
                        put16(d + 8 * x + 6, static_cast<u16>(s.c16(x, r / 2, 1) & 0xFFC0));
                    } else {
                        d[4 * x] = s.y8(x0, r);
                        d[4 * x + 1] = s.c8(x, r / 2, 0);
                        d[4 * x + 2] = s.y8(x1, r);
                        d[4 * x + 3] = s.c8(x, r / 2, 1);
                    }
                }
            }
            return true;
        }
        case YuvTarget::Ayuv:
            for (u32 r = 0; r < h; ++r) {
                u8* d = row(dst, pitch, r);
                for (u32 x = 0; x < w; ++x) {
                    d[4 * x] = s.c8(x / 2, r / 2, 1);  // V
                    d[4 * x + 1] = s.c8(x / 2, r / 2, 0);  // U
                    d[4 * x + 2] = s.y8(x, r);
                    d[4 * x + 3] = 0xFF;  // alpha opaque
                }
            }
            return true;
        case YuvTarget::Y410:
            for (u32 r = 0; r < h; ++r) {
                u8* d = row(dst, pitch, r);
                for (u32 x = 0; x < w; ++x) {
                    const u32 u = s.c16(x / 2, r / 2, 0) >> 6, y = s.y16(x, r) >> 6, v = s.c16(x / 2, r / 2, 1) >> 6;
                    const u32 px = u | (y << 10) | (v << 20) | (3u << 30);
                    std::memcpy(d + 4 * x, &px, 4);  // little-endian DWORD
                }
            }
            return true;
    }
    return false;
}

}  // namespace vitreo::media::codec
