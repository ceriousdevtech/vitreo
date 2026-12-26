// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_image_layout.hpp"

namespace vitreo::winapi::inline mfplat {

namespace {

constexpr u32 S_OK_HR = 0;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 MF_E_INVALIDMEDIATYPE_HR = 0xC00D36B4u;
/// Arithmetic overflow of a size computation (intsafe.h
/// INTSAFE_E_ARITHMETIC_OVERFLOW = HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW)).
constexpr u32 OVERFLOW_HR = 0x80070216u;

constexpr u64 align_up(u64 v, u64 a) { return (v + a - 1) / a * a; }

} // namespace

std::optional<MfFormatLayout> mf_layout_for_fourcc(u32 f) {
    using K = MfFormatLayout::Kind;
    switch (f) {
        // RGB: bottom-up DIBs (negative stride), DWORD-padded rows.
        case kD3dfmtX8R8G8B8:
        case kD3dfmtA8R8G8B8:
        case kD3dfmtA2B10G10R10: return MfFormatLayout{K::Packed, 4, true, true, 1};
        case kD3dfmtR8G8B8: return MfFormatLayout{K::Packed, 3, true, true, 1};
        case kD3dfmtR5G6B5:
        case kD3dfmtX1R5G5B5: return MfFormatLayout{K::Packed, 2, true, true, 1};
        // Recorded (mf_m1_addenda_probe "2D buffer addenda"): RGB8 is a
        // 1-byte bottom-up DIB with DWORD rows.
        case kD3dfmtP8: return MfFormatLayout{K::Packed, 1, true, true, 1};
        // Recorded: L8 strides like RGB, D16 like YUV; neither pads image rows.
        case kD3dfmtL8: return MfFormatLayout{K::Packed, 1, false, true, 1};
        case kD3dfmtD16: return MfFormatLayout{K::Packed, 2, false, false, 1};
        case kFourccYUY2:
        case kFourccUYVY: return MfFormatLayout{K::Packed, 2, true, false, 1};
        // Recorded: AYUV and Y210 are 4 bytes a pixel, top-down; Y210's
        // image size rounds the width to even (4:2:2 pairs).
        case kFourccAYUV: return MfFormatLayout{K::Packed, 4, true, false, 1};
        case kFourccY210: return MfFormatLayout{K::Packed, 4, true, false, 2};
        case kFourccNV12: return MfFormatLayout{K::SemiPlanar420, 1, false, false, 2};
        case kFourccP010: return MfFormatLayout{K::SemiPlanar420, 2, false, false, 2};
        case kFourccYV12:
        case kFourccIYUV:
        case kFourccI420: return MfFormatLayout{K::Planar420, 1, false, false, 2};
        case kFourccNV11: return MfFormatLayout{K::SemiPlanar411, 1, false, false, 4};
        default: return std::nullopt;
    }
}

Mf2DResult mf_2d_geometry(u32 fourcc, u32 w, u32 h, bool bottom_up) {
    Mf2DResult r;
    const auto layout = mf_layout_for_fourcc(fourcc);
    if (!layout) {
        r.hr = MF_E_INVALIDMEDIATYPE_HR;  // recorded "2d base-tag-0 64x64 -> c00d36b4"
        return r;
    }
    using K = MfFormatLayout::Kind;
    // Recorded: "MFCreate2DMediaBuffer RGB32 0x0 -> c00d36b4".
    if (w == 0 || h == 0) {
        r.hr = MF_E_INVALIDMEDIATYPE_HR;
        return r;
    }
    // Recorded: only packed formats may be bottom-up.
    if (bottom_up && layout->kind != K::Packed) {
        r.hr = MF_E_INVALIDMEDIATYPE_HR;
        return r;
    }
    const u64 row = static_cast<u64>(w) * layout->bytes_per_sample;
    u64 pitch = 0, contig = 0, max = 0;
    std::vector<MfPlane> planes;
    switch (layout->kind) {
        case K::Packed: {
            // Recorded: pitch is the row rounded up to 64 bytes; the
            // contiguous form keeps DWORD-padded rows.
            pitch = align_up(row, 64);
            const u64 crow = align_up(row, 4);
            contig = crow * h;
            max = pitch * h;
            planes.push_back({0, static_cast<u32>(pitch), static_cast<u32>(crow), h});
            break;
        }
        case K::SemiPlanar420: {
            // Y plane then one interleaved chroma plane of half the rows,
            // same pitch (Learn NV12 / P010). Recorded sizes: contiguous
            // luma rows of exactly the row bytes; chroma half the luma bytes.
            pitch = align_up(row, 64);
            contig = row * h + (row * h) / 2;
            max = pitch * h * 3 / 2;
            planes.push_back({0, static_cast<u32>(pitch), static_cast<u32>(row), h});
            planes.push_back({static_cast<u32>(pitch * h), static_cast<u32>(pitch),
                              static_cast<u32>(row), (h + 1) / 2});
            break;
        }
        case K::Planar420: {
            // Y plane then two chroma planes at half pitch and half rows
            // (Learn YV12: V then U; IYUV/I420: U then V; the order does
            // not change the geometry). Recorded: the luma pitch is a
            // multiple of 128 so each chroma pitch stays 64-aligned.
            pitch = align_up(row, 128);
            contig = row * h + static_cast<u64>(w / 2) * h;
            max = pitch * h * 3 / 2;
            const u64 cplane = pitch * h / 4;
            planes.push_back({0, static_cast<u32>(pitch), static_cast<u32>(row), h});
            planes.push_back({static_cast<u32>(pitch * h), static_cast<u32>(pitch / 2), w / 2, (h + 1) / 2});
            planes.push_back({static_cast<u32>(pitch * h + cplane), static_cast<u32>(pitch / 2), w / 2,
                              (h + 1) / 2});
            break;
        }
        case K::SemiPlanar411: {
            // Recorded (NV11 grid): the luma pitch is a multiple of 128 and
            // the interleaved UV plane (w/4 U+V pairs, every row) has half
            // that pitch; the contiguous form is Y rows then UV rows of w/2.
            pitch = align_up(row, 128);
            contig = row * h + static_cast<u64>(w / 2) * h;
            max = pitch * h * 3 / 2;
            planes.push_back({0, static_cast<u32>(pitch), static_cast<u32>(row), h});
            planes.push_back({static_cast<u32>(pitch * h), static_cast<u32>(pitch / 2), w / 2, h});
            break;
        }
    }
    if (pitch > 0x7FFFFFFFull) {
        r.hr = OVERFLOW_HR;
        return r;
    }
    // Recorded: a surface past 32 bits is still created; its DWORD lengths
    // wrap ("huge RGB32 65536x65536 -> ... max=0 contig=0 lock2d=00000000
    // pitch=262144 lock=80070216").
    r.geometry.contiguous_overflow = contig > 0xFFFFFFFFull;
    r.hr = S_OK_HR;
    r.geometry.abs_pitch = static_cast<u32>(pitch);
    r.geometry.pitch = bottom_up ? -static_cast<i32>(pitch) : static_cast<i32>(pitch);
    r.geometry.contiguous_length = static_cast<u32>(contig);
    r.geometry.max_length = static_cast<u32>(max);
    r.geometry.scan0_offset = bottom_up && h != 0 ? static_cast<u32>(pitch * (h - 1)) : 0u;
    r.geometry.planes = std::move(planes);
    return r;
}

u32 mf_calculate_image_size(bool video_base_guid, u32 fourcc, u32 w, u32 h, u32* out) {
    const auto layout = video_base_guid ? mf_layout_for_fourcc(fourcc) : std::nullopt;
    if (!layout) {
        // Recorded: unknown FourCC and MFAudioFormat_PCM -> E_INVALIDARG, 0.
        if (out) *out = 0;
        return E_INVALIDARG_HR;
    }
    const u64 aw = align_up(w, layout->image_width_align);
    const u64 row = aw * layout->bytes_per_sample;
    u64 size = 0;
    if (layout->kind == MfFormatLayout::Kind::Packed) {
        size = (layout->image_rows_dword ? align_up(row, 4) : row) * h;
    } else {
        // Recorded: 4:2:0 images round the width up to even (NV11 to 4),
        // then 3/2 of the luma bytes.
        size = row * h * 3 / 2;
    }
    if (size > 0xFFFFFFFFull) {
        // Recorded: "MFCalculateImageSize RGB32 65536x65536 -> 80070216 4294967295".
        if (out) *out = 0xFFFFFFFFu;
        return OVERFLOW_HR;
    }
    if (out) *out = static_cast<u32>(size);
    return S_OK_HR;
}

u32 mf_calculate_bitmap_image_size(i32 width, i32 height, u16 bits, u32 comp, u32 size_image, u32* out,
                                   bool* known) {
    constexpr u32 BI_RGB = 0;
    const u64 w = static_cast<u64>(width < 0 ? -static_cast<i64>(width) : width);
    const u64 h = static_cast<u64>(height < 0 ? -static_cast<i64>(height) : height);
    if (comp == BI_RGB) {
        if (bits != 1 && bits != 4 && bits != 8 && bits != 16 && bits != 24 && bits != 32) return E_INVALIDARG_HR;
        *known = true;
        const u64 size = (w * bits + 31) / 32 * 4 * h;
        if (size > 0xFFFFFFFFull) {
            *out = 0xFFFFFFFFu;  // recorded "65536x65536 -> 80070216 size=4294967295"
            return OVERFLOW_HR;
        }
        *out = static_cast<u32>(size);
        return S_OK_HR;
    }
    if (comp == 3) return E_INVALIDARG_HR;  // BI_BITFIELDS: recorded
    u32 img = 0;
    const u32 hr = mf_calculate_image_size(true, comp, static_cast<u32>(w), static_cast<u32>(h), &img);
    if (hr == OVERFLOW_HR) {
        *known = true;
        *out = 0xFFFFFFFFu;
        return hr;
    }
    if (hr == S_OK_HR) {
        *known = true;
        *out = img;
        return S_OK_HR;
    }
    *known = false;  // recorded "H264 ... size=<biSizeImage> known=0"
    *out = size_image;
    return S_OK_HR;
}

u32 mf_get_plane_size(u32 fourcc, u32 w, u32 h, u32* out) {
    const auto layout = mf_layout_for_fourcc(fourcc);
    if (!layout) {
        // Recorded: "MFGetPlaneSize unknown fourcc -> 00000000 0".
        if (out) *out = 0;
        return S_OK_HR;
    }
    const u64 row = static_cast<u64>(w) * layout->bytes_per_sample;
    const u64 size = layout->kind == MfFormatLayout::Kind::Packed ? align_up(row, 4) * h
                                                                  : row * h + (row * h) / 2;
    if (size > 0xFFFFFFFFull) {
        // Recorded: "MFGetPlaneSize RGB32 65536x65536 -> 00000000 0".
        if (out) *out = 0;
        return S_OK_HR;
    }
    if (out) *out = static_cast<u32>(size);
    return S_OK_HR;
}

u32 mf_get_stride_for_bitmap_info_header(u32 fourcc, u32 w, i32* out) {
    const auto layout = mf_layout_for_fourcc(fourcc);
    if (!layout) {
        // Recorded: "... unknown fourcc -> c00d36b4 0".
        if (out) *out = 0;
        return MF_E_INVALIDMEDIATYPE_HR;
    }
    const u64 row = static_cast<u64>(w) * layout->bytes_per_sample;
    const u64 stride = layout->kind == MfFormatLayout::Kind::Packed ? align_up(row, 4) : row;
    if (stride > 0x7FFFFFFFull) {
        // Recorded: "... RGB32 width 2^30 -> c00d36b4 0".
        if (out) *out = 0;
        return MF_E_INVALIDMEDIATYPE_HR;
    }
    if (out) *out = layout->stride_negative ? -static_cast<i32>(stride) : static_cast<i32>(stride);
    return S_OK_HR;
}

} // namespace vitreo::winapi::mfplat
