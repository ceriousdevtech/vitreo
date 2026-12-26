// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_video_frame.hpp"

#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_image_layout.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "winapi/media/mft/mft_sample_io.hpp"

#include <array>
#include <cstring>

namespace vitreo::winapi::inline mft {

using vitreo::media::PixelFormat;
using namespace mft;

namespace {

constexpr u32 fcc(char a, char b, char c, char d) {
    return static_cast<u32>(static_cast<u8>(a)) | (static_cast<u32>(static_cast<u8>(b)) << 8) |
           (static_cast<u32>(static_cast<u8>(c)) << 16) | (static_cast<u32>(static_cast<u8>(d)) << 24);
}

// uuids.h MEDIASUBTYPE_RGB8 .. _RGB32: {e436eb7a..7e-524f-11ce-9f53-0020af0ba770}.
constexpr MfGuid ds_rgb(u32 data1) { return mf_guid(data1, 0x524f, 0x11ce, 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70); }

struct Entry {
    u32 data1;  // base-GUID Data1: a FourCC or a D3DFMT value (mfapi.h)
    PixelFormat format;
};

// mfapi.h DEFINE_MEDIATYPE_GUID values; D3DFMT_A8B8G8R8 = 32 (d3d9types.h).
constexpr Entry kBase[] = {
    {fcc('N', 'V', '1', '2'), PixelFormat::NV12}, {fcc('N', 'V', '2', '1'), PixelFormat::NV21},
    {fcc('N', 'V', '1', '1'), PixelFormat::NV11}, {fcc('P', '2', '0', '8'), PixelFormat::P208},
    {fcc('P', '0', '1', '0'), PixelFormat::P010}, {fcc('P', '0', '1', '6'), PixelFormat::P016},
    {fcc('Y', 'V', '1', '2'), PixelFormat::YV12}, {fcc('I', '4', '2', '0'), PixelFormat::I420},
    {fcc('I', 'Y', 'U', 'V'), PixelFormat::IYUV}, {fcc('I', '4', '2', '2'), PixelFormat::I422},
    {fcc('I', '4', '4', '4'), PixelFormat::I444}, {fcc('Y', 'V', 'U', '9'), PixelFormat::YVU9},
    {fcc('Y', 'U', 'Y', '2'), PixelFormat::YUY2}, {fcc('U', 'Y', 'V', 'Y'), PixelFormat::UYVY},
    {fcc('Y', 'V', 'Y', 'U'), PixelFormat::YVYU}, {fcc('Y', '2', '1', '0'), PixelFormat::Y210},
    {fcc('Y', '2', '1', '6'), PixelFormat::Y216}, {fcc('v', '2', '1', '6'), PixelFormat::V216},
    {fcc('V', '2', '1', '6'), PixelFormat::V216}, {fcc('Y', '4', '1', 'P'), PixelFormat::Y41P},
    {fcc('Y', '4', '1', 'T'), PixelFormat::Y41T}, {fcc('Y', '4', '2', 'T'), PixelFormat::Y42T},
    {fcc('A', 'Y', 'U', 'V'), PixelFormat::AYUV}, {fcc('Y', '4', '1', '0'), PixelFormat::Y410},
    {fcc('Y', '4', '1', '6'), PixelFormat::Y416}, {fcc('v', '4', '1', '0'), PixelFormat::V410},
    {fcc('V', '4', '1', '0'), PixelFormat::V410}, {22, PixelFormat::RGB32},
    {21, PixelFormat::ARGB32}, {32, PixelFormat::ABGR32},
    {20, PixelFormat::RGB24}, {24, PixelFormat::RGB555},
    {23, PixelFormat::RGB565}, {41, PixelFormat::RGB8},
    {31, PixelFormat::A2R10G10B10}, {113, PixelFormat::A16B16G16R16F},
    {50, PixelFormat::L8}, {81, PixelFormat::L16},
    {80, PixelFormat::D16},
};

struct DsEntry {
    u32 ds_data1;
    u32 d3dfmt;
    PixelFormat format;
};
constexpr DsEntry kDirectShow[] = {
    {0xe436eb7a, 41, PixelFormat::RGB8},
    {0xe436eb7b, 23, PixelFormat::RGB565},
    {0xe436eb7c, 24, PixelFormat::RGB555},
    {0xe436eb7d, 20, PixelFormat::RGB24},
    {0xe436eb7e, 22, PixelFormat::RGB32},
};

bool is_rgb(PixelFormat f) { return !vitreo::media::pixel_format_info(f).yuv; }

/// The D3DFMT a subtype's RGB layout has (for MFGetStrideForBitmapInfoHeader's sign).
std::optional<u32> rgb_d3dfmt(const MfGuid& s) {
    if (mfguid::is_base(s)) return s.data1;
    for (const auto& e : kDirectShow)
        if (ds_rgb(e.ds_data1) == s) return e.d3dfmt;
    return std::nullopt;
}

i32 read_i32(const u8* p) {
    i32 v;
    std::memcpy(&v, p, 4);
    return v;
}

}  // namespace

std::optional<PixelFormat> mft_pixel_format_of(const MfGuid& s) {
    if (mfguid::is_base(s)) {
        for (const auto& e : kBase)
            if (e.data1 == s.data1) return e.format;
        return std::nullopt;
    }
    for (const auto& e : kDirectShow)
        if (ds_rgb(e.ds_data1) == s) return e.format;
    return std::nullopt;
}

std::optional<MfGuid> mft_subtype_from_name(std::string_view n) {
    // MFVideoFormat_* short names (mfapi.h values).
    static constexpr struct {
        const char* name;
        u32 data1;
    } kNames[] = {
        {"L8", 50}, {"L16", 81}, {"D16", 80}, {"IYUV", fcc('I', 'Y', 'U', 'V')}, {"YV12", fcc('Y', 'V', '1', '2')},
        {"NV12", fcc('N', 'V', '1', '2')}, {"NV21", fcc('N', 'V', '2', '1')}, {"420O", fcc('4', '2', '0', 'O')},
        {"P010", fcc('P', '0', '1', '0')}, {"P016", fcc('P', '0', '1', '6')}, {"UYVY", fcc('U', 'Y', 'V', 'Y')},
        {"YUY2", fcc('Y', 'U', 'Y', '2')}, {"Y210", fcc('Y', '2', '1', '0')}, {"Y216", fcc('Y', '2', '1', '6')},
        {"NV11", fcc('N', 'V', '1', '1')}, {"AYUV", fcc('A', 'Y', 'U', 'V')}, {"Y410", fcc('Y', '4', '1', '0')},
        {"ARGB32", 21}, {"RGB32", 22}, {"A2R10G10B10", 31}, {"Y416", fcc('Y', '4', '1', '6')}, {"A16B16G16R16F", 113},
        {"RGB24", 20}, {"I420", fcc('I', '4', '2', '0')}, {"YVYU", fcc('Y', 'V', 'Y', 'U')}, {"RGB555", 24},
        {"RGB565", 23}, {"RGB8", 41}, {"Y41P", fcc('Y', '4', '1', 'P')}, {"Y41T", fcc('Y', '4', '1', 'T')},
        {"Y42T", fcc('Y', '4', '2', 'T')},
    };
    for (const auto& e : kNames)
        if (n == e.name) return mfguid::base_with(e.data1);
    if (n.size() == 11 && n.substr(0, 7) == "fourcc-") return mfguid::base_with(fcc(n[7], n[8], n[9], n[10]));
    if (n.size() > 9 && n.substr(0, 9) == "base-tag-") {
        u32 v = 0;
        for (char c : n.substr(9)) {
            if (c < '0' || c > '9') return std::nullopt;
            v = v * 10 + static_cast<u32>(c - '0');
        }
        return mfguid::base_with(v);
    }
    return std::nullopt;
}

MfGuid mft_directshow_subtype(const MfGuid& s) {
    if (!mfguid::is_base(s)) return s;
    for (const auto& e : kDirectShow)
        if (e.d3dfmt == s.data1) return ds_rgb(e.ds_data1);
    return s;
}

std::optional<u32> mft_default_stride(const MfGuid& subtype, PixelFormat f, u32 width) {
    // "CC after NV12 out 13 count -> 10" (V216) and "out 14" (V410): no
    // MF_MT_DEFAULT_STRIDE.
    if (f == PixelFormat::V216 || f == PixelFormat::V410) return std::nullopt;
    (void)subtype;
    const u64 row = vitreo::media::pixel_min_pitch(f, width);
    // "out 10 ... MF_MT_DEFAULT_STRIDE -> u32=528" (RGB24), DWORD rows for RGB.
    return static_cast<u32>(is_rgb(f) ? (row + 3) / 4 * 4 : row);
}

u64 mft_image_size(PixelFormat f, u32 width, u32 height, u32 abs_stride) {
    vitreo::media::PixelImage im;
    u64 total = 0;
    if (!vitreo::media::pixel_layout(f, width, height, static_cast<i64>(abs_stride), nullptr, im, &total)) return 0;
    return total;
}

std::vector<u8> mft_video_area(const vitreo::media::PixelRect& r) {
    // MFVideoArea: MFOffset OffsetX {WORD fract; short value}, OffsetY, SIZE {LONG cx, cy}.
    std::vector<u8> b(16, 0);
    const i16 x = static_cast<i16>(r.left), y = static_cast<i16>(r.top);
    const i32 cx = r.width(), cy = r.height();
    std::memcpy(b.data() + 2, &x, 2);
    std::memcpy(b.data() + 6, &y, 2);
    std::memcpy(b.data() + 8, &cx, 4);
    std::memcpy(b.data() + 12, &cy, 4);
    return b;
}

std::optional<vitreo::media::PixelRect> mft_parse_video_area(const std::vector<u8>& b) {
    if (b.size() < 16) return std::nullopt;
    i16 x, y;
    std::memcpy(&x, b.data() + 2, 2);
    std::memcpy(&y, b.data() + 6, 2);
    const i32 cx = read_i32(b.data() + 8), cy = read_i32(b.data() + 12);
    return vitreo::media::PixelRect{x, y, x + cx, y + cy};
}

u32 mft_parse_video_type(const mfconv::Items& t, MftVideoType& out) {
    const auto major = mfconv::get_guid(t, mfguid::MF_MT_MAJOR_TYPE);
    const auto sub = mfconv::get_guid(t, mfguid::MF_MT_SUBTYPE);
    if (!major || *major != mfguid::MFMediaType_Video || !sub) return kMfEInvalidMediaType;
    const auto fmt = mft_pixel_format_of(*sub);
    if (!fmt) return kMfEInvalidMediaType;
    const auto size = mfconv::get_u64(t, mfguid::MF_MT_FRAME_SIZE);
    if (!size) return kEInvalidArg;
    out = MftVideoType{};
    out.subtype = *sub;
    out.format = *fmt;
    out.width = static_cast<u32>(*size >> 32);
    out.height = static_cast<u32>(*size);
    if (out.width == 0 || out.height == 0) return kEInvalidArg;
    if (auto s = mfconv::get_u32(t, mfguid::MF_MT_DEFAULT_STRIDE)) {
        out.stride = static_cast<i32>(*s);
    } else {
        const u32 d = static_cast<u32>(vitreo::media::pixel_min_pitch(*fmt, out.width));
        const u32 aligned = is_rgb(*fmt) ? (d + 3) / 4 * 4 : d;
        i32 sign_probe = 0;
        // Learn "Image Stride": without the attribute, an RGB picture has the
        // orientation MFGetStrideForBitmapInfoHeader gives (bottom-up DIBs).
        const auto d3d = rgb_d3dfmt(*sub);
        const bool bottom_up = is_rgb(*fmt) && d3d && mf_get_stride_for_bitmap_info_header(*d3d, out.width, &sign_probe) == kSOk &&
                               sign_probe < 0;
        out.stride = bottom_up ? -static_cast<i32>(aligned) : static_cast<i32>(aligned);
    }
    const u32 abs_stride = static_cast<u32>(out.stride < 0 ? -static_cast<i64>(out.stride) : out.stride);
    if (abs_stride < vitreo::media::pixel_min_pitch(*fmt, out.width)) return kMfEInvalidMediaType;
    if (out.stride < 0 && vitreo::media::pixel_format_info(*fmt).planes != 1) return kMfEInvalidMediaType;
    const u64 img = mft_image_size(*fmt, out.width, out.height, abs_stride);
    if (img == 0 || img > 0xFFFFFFFFull) return kMfEInvalidMediaType;
    out.image_size = static_cast<u32>(img);
    // MFVideoTransferMatrix: 1 BT709, 2 BT601, 3 SMPTE240M, 4 BT2020_10, 5 BT2020_12.
    switch (mfconv::get_u32(t, mfguid::MF_MT_YUV_MATRIX).value_or(0)) {
        case 1: out.color.matrix = vitreo::media::ColorSpec::Matrix::BT709; break;
        case 3: out.color.matrix = vitreo::media::ColorSpec::Matrix::SMPTE240M; break;
        case 4: case 5: out.color.matrix = vitreo::media::ColorSpec::Matrix::BT2020; break;
        default: out.color.matrix = vitreo::media::ColorSpec::Matrix::BT601; break;
    }
    out.color.full_range = mfconv::get_u32(t, mfguid::MF_MT_VIDEO_NOMINAL_RANGE).value_or(0) == 1;
    out.color.chroma_siting = mfconv::get_u32(t, mfguid::MF_MT_VIDEO_CHROMA_SITING).value_or(0);
    out.interlace_mode = mfconv::get_u32(t, mfguid::MF_MT_INTERLACE_MODE).value_or(0);
    out.interlaced = out.interlace_mode == 3 || out.interlace_mode == 4 || out.interlace_mode == 7;
    if (const auto* pal = mfconv::get_blob(t, mfguid::MF_MT_PALETTE)) {
        const usize n = std::min<usize>(pal->size() / 4, 256);
        for (usize i = 0; i < n; ++i) std::memcpy(&out.palette[i], pal->data() + 4 * i, 4);
        out.has_palette = n > 0;
    }
    if (const auto* b = mfconv::get_blob(t, mfguid::MF_MT_MINIMUM_DISPLAY_APERTURE)) out.min_aperture = mft_parse_video_area(*b);
    if (const auto* b = mfconv::get_blob(t, mfguid::MF_MT_GEOMETRIC_APERTURE)) out.geo_aperture = mft_parse_video_area(*b);
    if (const auto* b = mfconv::get_blob(t, mfguid::MF_MT_PAN_SCAN_APERTURE)) out.pan_scan = mft_parse_video_area(*b);
    out.rotation = mfconv::get_u32(t, MF_MT_VIDEO_ROTATION).value_or(0);
    if (auto r = mfconv::get_u64(t, mfguid::MF_MT_FRAME_RATE))
        out.frame_rate = std::make_pair(static_cast<u32>(*r >> 32), static_cast<u32>(*r));
    if (auto r = mfconv::get_u64(t, mfguid::MF_MT_PIXEL_ASPECT_RATIO))
        out.pixel_aspect = std::make_pair(static_cast<u32>(*r >> 32), static_cast<u32>(*r));
    return kSOk;
}

bool mft_picture_view(const MftVideoType& t, u8* base, u64 bytes, vitreo::media::PixelImage& out) {
    u64 total = 0;
    if (!vitreo::media::pixel_layout(t.format, t.width, t.height, t.stride, base, out, &total)) return false;
    return total <= bytes;
}

u32 mft_write_picture(Marshaler& m, MftOutputTarget& target, const MftVideoType& t, const std::vector<u8>& picture) {
    // A Direct3D 9 surface's size is known only once it is locked
    // (MftOutputTarget::lock_surface); its planes follow its own height, so
    // a surface of another size than the type is refused as a short buffer.
    if (!target.has_buffer() || (!target.is_surface() && target.max_length() < t.image_size)) return kEInvalidArg;
    GuestAddr data = 0;
    i32 pitch = 0;
    u32 hr = target.lock(m, data, pitch);
    if (hr != kSOk) return hr;
    if (target.is_surface() && (target.surface_width() != t.width || target.surface_height() != t.height ||
                                target.max_length() == 0)) {
        (void)target.unlock(m, 0);
        return kEInvalidArg;
    }
    const bool same = pitch == 0 || pitch == t.stride;
    if (same) {
        // Lock: the contiguous picture, scanline 0 first in memory for a
        // top-down type, last for a bottom-up one (as stored).
        GuestAddr start = data;
        if (pitch != 0 && pitch < 0) start = data - static_cast<GuestAddr>(static_cast<u64>(-static_cast<i64>(pitch)) * (t.height - 1));
        if (m.memory().write_bytes(start, picture.data(), t.image_size).is_err()) hr = kEPointer;
    } else {
        // Lock2D with another pitch: re-lay each plane's rows.
        vitreo::media::PixelImage src, dst;
        u64 dst_total = 0;
        const i64 apitch = pitch < 0 ? -static_cast<i64>(pitch) : pitch;
        std::vector<u8> scratch;
        if (!vitreo::media::pixel_layout(t.format, t.width, t.height, pitch, nullptr, dst, &dst_total) ||
            !mft_picture_view(t, const_cast<u8*>(picture.data()), picture.size(), src)) {
            hr = kEInvalidArg;
        } else if (dst_total > target.max_length()) {
            hr = kEInvalidArg;
        } else {
            scratch.assign(dst_total, 0);
            (void)vitreo::media::pixel_layout(t.format, t.width, t.height, pitch, scratch.data(), dst, nullptr);
            const auto& info = vitreo::media::pixel_format_info(t.format);
            for (u32 p = 0; p < info.planes; ++p) {
                const u32 rows = vitreo::media::pixel_plane_rows(t.format, p, t.height);
                const u64 row_bytes = std::min<u64>(static_cast<u64>(std::llabs(src.pitch[p])), static_cast<u64>(std::llabs(dst.pitch[p])));
                for (u32 r = 0; r < rows; ++r)
                    std::memcpy(dst.plane[p] + static_cast<i64>(r) * dst.pitch[p], src.plane[p] + static_cast<i64>(r) * src.pitch[p], row_bytes);
            }
            GuestAddr start = data;
            if (pitch < 0) start = data - static_cast<GuestAddr>(static_cast<u64>(apitch) * (t.height - 1));
            if (m.memory().write_bytes(start, scratch.data(), scratch.size()).is_err()) hr = kEPointer;
        }
    }
    const u32 uhr = target.unlock(m, hr == kSOk ? t.image_size : 0);
    return hr == kSOk ? uhr : hr;
}

}  // namespace vitreo::winapi::mft
