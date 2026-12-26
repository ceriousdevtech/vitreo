// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_video_frame.hpp
/// @brief What the two video converter MFTs (colour converter, video
/// processor) share: an uncompressed video media type read into a
/// media::PixelFormat picture description, the default stride and image
/// size of each subtype, and the copy of a sample's payload into a
/// media::PixelImage and of a converted picture into an output sample.
///
/// Contract sources: Learn "Video Subtype GUIDs", "Uncompressed RGB Video
/// Subtypes" (the DirectShow MEDIASUBTYPE_RGB8 / 565 / 555 / 24 / 32 GUIDs,
/// {e436eb7a..7e-524f-11ce-9f53-0020af0ba770}, name the same layouts as
/// the MFVideoFormat ones; uuids.h), "Image Stride" (MF_MT_DEFAULT_STRIDE:
/// a negative stride is a bottom-up picture), MF_MT_FRAME_SIZE,
/// MF_MT_YUV_MATRIX (MFVideoTransferMatrix: 1 BT709, 2 BT601, 3 SMPTE240M,
/// 4 / 5 BT2020; unknown is treated as BT.601), MF_MT_VIDEO_NOMINAL_RANGE
/// (MFNominalRange_0_255 = 1 is full range, everything else studio),
/// MF_MT_VIDEO_CHROMA_SITING, MF_MT_INTERLACE_MODE (MFVideoInterlaceMode:
/// 3, 4 and 7 carry two fields), MF_MT_PALETTE (MFPaletteEntry[]),
/// MF_MT_MINIMUM_DISPLAY_APERTURE / GEOMETRIC_APERTURE / PAN_SCAN_APERTURE
/// (MFVideoArea: MFOffset x, y = {WORD fract; short value}, SIZE cx, cy;
/// 16 bytes), MF_MT_VIDEO_ROTATION.
/// Default strides (mf_m5_converter_probe "CC after NV12 out N
/// MF_MT_DEFAULT_STRIDE"): the minimum row of plane 0, RGB rows rounded up to
/// 4 bytes; the converters give v216 / V216 / v410 / V410 no default stride.

#pragma once

#include <vitreo/common.hpp>
#include "media/codec/pixel_convert.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <optional>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline mft {

class MftOutputTarget;

/// The pixel format a video subtype names (MFVideoFormat_* or the DirectShow
/// RGB subtypes), if the converters know it.
[[nodiscard]] std::optional<vitreo::media::PixelFormat> mft_pixel_format_of(const MfGuid& subtype);
/// DirectShow's MEDIASUBTYPE_RGB* GUID of an RGB format (RGB8, RGB565,
/// RGB555, RGB24, RGB32), or the subtype itself.
[[nodiscard]] MfGuid mft_directshow_subtype(const MfGuid& subtype);

/// The subtype a recorded short name designates (the probes' short_sub:
/// "NV12", "RGB32", ..., "fourcc-I422", "base-tag-32"); used by tables
/// generated from the recordings (mft_video_processor_caps.inc).
[[nodiscard]] std::optional<MfGuid> mft_subtype_from_name(std::string_view name);

/// The minimum stride of plane 0 the converters report (RGB rows rounded up
/// to DWORDs), or nullopt for the subtypes they give none (v216, v410).
[[nodiscard]] std::optional<u32> mft_default_stride(const MfGuid& subtype, vitreo::media::PixelFormat f, u32 width);
/// The bytes of a w x h picture of format f whose plane 0 has |stride| bytes a row.
[[nodiscard]] u64 mft_image_size(vitreo::media::PixelFormat f, u32 width, u32 height, u32 abs_stride);

struct MftVideoType {
    MfGuid subtype{};
    vitreo::media::PixelFormat format{vitreo::media::PixelFormat::Count};
    u32 width{0}, height{0};
    i32 stride{0};          ///< MF_MT_DEFAULT_STRIDE or the default (sign = orientation)
    u32 image_size{0};      ///< the bytes of one picture at |stride|
    vitreo::media::ColorSpec color;
    bool interlaced{false};
    vitreo::media::PixelPalette palette{};
    bool has_palette{false};
    std::optional<vitreo::media::PixelRect> min_aperture, geo_aperture, pan_scan;
    u32 rotation{0};
    std::optional<std::pair<u32, u32>> frame_rate, pixel_aspect;
    u32 interlace_mode{0};
};

/// Reads a video type. MF_E_INVALIDMEDIATYPE for another major type or a
/// subtype the converters do not know; E_INVALIDARG without
/// MF_MT_FRAME_SIZE or with a zero dimension.
[[nodiscard]] u32 mft_parse_video_type(const mfconv::Items& t, MftVideoType& out);

/// MFVideoArea blob (16 bytes) of a rectangle and back.
[[nodiscard]] std::vector<u8> mft_video_area(const vitreo::media::PixelRect& r);
[[nodiscard]] std::optional<vitreo::media::PixelRect> mft_parse_video_area(const std::vector<u8>& blob);

/// A view of a contiguous picture of type t at base (MFT input payloads are
/// contiguous at the type's stride, bottom-up when it is negative).
[[nodiscard]] bool mft_picture_view(const MftVideoType& t, u8* base, u64 bytes, vitreo::media::PixelImage& out);

/// Writes a picture of type t, held contiguous at t's stride in @p picture,
/// into target: Lock2D (rows re-laid at the buffer's pitch, which may be
/// negative) or Lock (the bytes as they are), then SetCurrentLength of the
/// picture's size and Unlock. E_INVALIDARG when the buffer is smaller than
/// the picture (mf_m5_converter_probe "16-byte buffer out -> 80070057").
[[nodiscard]] u32 mft_write_picture(Marshaler& m, MftOutputTarget& target, const MftVideoType& t,
                                    const std::vector<u8>& picture);

}  // namespace vitreo::winapi::mft
