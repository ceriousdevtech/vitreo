// SPDX-License-Identifier: LGPL-2.1-only

#include "media/codec/pixel_formats.hpp"

namespace vitreo::media {

namespace {

using F = PixelFormat;

//                              name     planes dx dy bits  yuv   alpha  palette
constexpr std::array<PixelFormatInfo, static_cast<usize>(F::Count)> kInfo{{
    {"NV12", 2, 2, 2, 8, true, false, false},
    {"NV21", 2, 2, 2, 8, true, false, false},
    {"NV11", 2, 4, 1, 8, true, false, false},
    {"P208", 2, 2, 1, 8, true, false, false},
    {"P010", 2, 2, 2, 10, true, false, false},
    {"P016", 2, 2, 2, 16, true, false, false},
    {"YV12", 3, 2, 2, 8, true, false, false},
    {"I420", 3, 2, 2, 8, true, false, false},
    {"IYUV", 3, 2, 2, 8, true, false, false},
    {"I422", 3, 2, 1, 8, true, false, false},
    {"I444", 3, 1, 1, 8, true, false, false},
    {"YVU9", 3, 4, 4, 8, true, false, false},
    {"YUY2", 1, 2, 1, 8, true, false, false},
    {"UYVY", 1, 2, 1, 8, true, false, false},
    {"YVYU", 1, 2, 1, 8, true, false, false},
    {"Y210", 1, 2, 1, 10, true, false, false},
    {"Y216", 1, 2, 1, 16, true, false, false},
    {"V216", 1, 2, 1, 16, true, false, false},
    {"Y41P", 1, 4, 1, 8, true, false, false},
    {"Y41T", 1, 4, 1, 8, true, true, false},
    {"Y42T", 1, 2, 1, 8, true, true, false},
    {"AYUV", 1, 1, 1, 8, true, true, false},
    {"Y410", 1, 1, 1, 10, true, true, false},
    {"Y416", 1, 1, 1, 16, true, true, false},
    {"V410", 1, 1, 1, 10, true, false, false},
    {"RGB32", 1, 1, 1, 8, false, false, false},
    {"ARGB32", 1, 1, 1, 8, false, true, false},
    {"ABGR32", 1, 1, 1, 8, false, true, false},
    {"RGB24", 1, 1, 1, 8, false, false, false},
    {"RGB555", 1, 1, 1, 5, false, false, false},
    {"RGB565", 1, 1, 1, 6, false, false, false},
    {"RGB8", 1, 1, 1, 8, false, false, true},
    {"A2R10G10B10", 1, 1, 1, 10, false, true, false},
    {"A16B16G16R16F", 1, 1, 1, 16, false, true, false},
    {"L8", 1, 1, 1, 8, true, false, false},
    {"L16", 1, 1, 1, 16, true, false, false},
    {"D16", 1, 1, 1, 16, true, false, false},
}};

u64 ceil_div(u64 a, u64 b) { return (a + b - 1) / b; }

}  // namespace

const PixelFormatInfo& pixel_format_info(PixelFormat f) {
    return kInfo[static_cast<usize>(f) < kInfo.size() ? static_cast<usize>(f) : 0];
}

u64 pixel_min_pitch(PixelFormat f, u32 w) {
    switch (f) {
        case F::NV12: case F::NV21: case F::NV11: case F::P208:
        case F::YV12: case F::I420: case F::IYUV: case F::I422: case F::I444: case F::YVU9:
        case F::RGB8: case F::L8:
            return w;
        case F::P010: case F::P016: case F::RGB555: case F::RGB565: case F::L16: case F::D16:
            return 2ull * w;
        case F::YUY2: case F::UYVY: case F::YVYU: case F::Y42T:
            return 4 * ceil_div(w, 2);
        case F::Y210: case F::Y216: case F::V216:
            return 8 * ceil_div(w, 2);
        case F::Y41P: case F::Y41T:
            return 12 * ceil_div(w, 8);  // 8 pixels in 12 bytes (Learn Y41P)
        case F::AYUV: case F::Y410: case F::V410:
        case F::RGB32: case F::ARGB32: case F::ABGR32: case F::A2R10G10B10:
            return 4ull * w;
        case F::Y416: case F::A16B16G16R16F:
            return 8ull * w;
        case F::RGB24:
            return 3ull * w;
        case F::Count: break;
    }
    return 0;
}

u32 pixel_plane_rows(PixelFormat f, u32 plane, u32 h) {
    if (plane == 0) return h;
    const auto& i = pixel_format_info(f);
    return static_cast<u32>(ceil_div(h, i.chroma_div_y));
}

bool pixel_layout(PixelFormat f, u32 w, u32 h, i64 pitch0, u8* base, PixelImage& out, u64* total_bytes) {
    if (f >= F::Count || w == 0 || h == 0) return false;
    const auto& info = pixel_format_info(f);
    const u64 apitch = static_cast<u64>(pitch0 < 0 ? -pitch0 : pitch0);
    if (apitch < pixel_min_pitch(f, w)) return false;
    if (pitch0 < 0 && info.planes != 1) return false;
    out = PixelImage{};
    out.format = f;
    out.width = w;
    out.height = h;
    out.pitch[0] = pitch0;
    out.plane[0] = base == nullptr ? nullptr : (pitch0 < 0 ? base + apitch * (h - 1) : base);
    u64 total = apitch * h;
    i64 cpitch = 0;
    switch (f) {
        case F::NV12: case F::NV21: case F::P208: case F::P010: case F::P016:
            cpitch = static_cast<i64>(apitch);
            break;
        case F::NV11: case F::YV12: case F::I420: case F::IYUV: case F::I422:
            cpitch = static_cast<i64>(apitch / 2);
            break;
        case F::I444:
            cpitch = static_cast<i64>(apitch);
            break;
        case F::YVU9:
            cpitch = static_cast<i64>(apitch / 4);
            break;
        default:
            break;
    }
    if (info.planes > 1) {
        const u64 cw = ceil_div(w, info.chroma_div_x);
        const u64 sample = (f == F::P010 || f == F::P016) ? 2 : 1;
        const u64 crow = info.planes == 2 ? 2 * cw * sample : cw;
        if (static_cast<u64>(cpitch) < crow) return false;
    }
    for (u32 p = 1; p < info.planes; ++p) {
        out.pitch[p] = cpitch;
        out.plane[p] = base == nullptr ? nullptr : base + total;
        total += static_cast<u64>(cpitch) * pixel_plane_rows(f, p, h);
    }
    if (total_bytes) *total_bytes = total;
    return true;
}

}  // namespace vitreo::media
