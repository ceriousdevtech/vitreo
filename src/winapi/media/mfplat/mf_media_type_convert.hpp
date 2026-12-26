// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_media_type_convert.hpp
/// @brief The pure half of the Media Foundation media-type helpers: the
/// conversions between an attribute set and WAVEFORMATEX(EXTENSIBLE),
/// VIDEOINFOHEADER(2), MPEG1VIDEOINFO / MPEG2VIDEOINFO, MFVIDEOFORMAT and
/// AM_MEDIA_TYPE, MFCompareFullToPartialMediaType,
/// MFAverageTimePerFrameToFrameRate / MFFrameRateToAverageTimePerFrame and
/// the MFStandardVideoFormat initialisers. No guest memory: structures are
/// byte vectors in their SDK layout, attribute sets are item lists.
///
/// Contract sources: Learn (each function's page, "Media Type Attributes",
/// "Converting Between Media Types and AM_MEDIA_TYPE", MFVideoFlags,
/// MFStandardVideoFormat); struct layouts from mmreg.h, ksmedia.h,
/// amvideo.h, dvdmedia.h, strmif.h and mfobjects.h (SDK 10.0.26100); and
/// what Learn leaves open (which fields become attributes, the
/// extensible-format choice, default channel masks, aperture and stride
/// signs, frame-rate tolerance, colour-field ranges, the AM format chosen
/// for GUID_NULL) from the winoracle recordings mf_platform_probe and
/// mf_m1_types_probe{64,32}.expected. Every row of those is replayed by
/// tests/winapi/media/test_mf_media_type_helpers.cpp.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_attribute_store.hpp"

#include <optional>
#include <vector>

namespace vitreo::winapi::mfconv {

using Item = MfAttributeStore::Item;
using Items = std::vector<Item>;

// ---- item access ----------------------------------------------------------
[[nodiscard]] const Item* find(const Items& items, const MfGuid& key);
[[nodiscard]] std::optional<u32> get_u32(const Items& items, const MfGuid& key);
[[nodiscard]] std::optional<u64> get_u64(const Items& items, const MfGuid& key);
[[nodiscard]] std::optional<MfGuid> get_guid(const Items& items, const MfGuid& key);
[[nodiscard]] const std::vector<u8>* get_blob(const Items& items, const MfGuid& key);
void put_u32(Items& items, const MfGuid& key, u32 v);
void put_u64(Items& items, const MfGuid& key, u64 v);
void put_pair(Items& items, const MfGuid& key, u32 hi, u32 lo);
void put_guid(Items& items, const MfGuid& key, const MfGuid& v);
void put_blob(Items& items, const MfGuid& key, std::vector<u8> v);

// ---- struct sizes (SDK layouts; the same on x86 and x64) -------------------
inline constexpr u32 kWaveFormatExSize = 18;
inline constexpr u32 kWaveFormatExtensibleSize = 40;
inline constexpr u32 kVideoInfoHeaderSize = 88;
inline constexpr u32 kVideoInfoHeader2Size = 112;
inline constexpr u32 kMpeg1SequenceOffset = 96;   // FIELD_OFFSET(MPEG1VIDEOINFO, bSequenceHeader)
inline constexpr u32 kMpeg1VideoInfoSize = 104;   // sizeof(MPEG1VIDEOINFO)
inline constexpr u32 kMpeg2SequenceOffset = 132;  // FIELD_OFFSET(MPEG2VIDEOINFO, dwSequenceHeader)
inline constexpr u32 kMpeg2VideoInfoSize = 136;   // sizeof(MPEG2VIDEOINFO)
inline constexpr u32 kMfVideoFormatSize = 176;    // sizeof(MFVIDEOFORMAT)

// ---- audio ----------------------------------------------------------------
/// MFInitMediaTypeFromWaveFormatEx: the attributes of @p wfx (@p cb bytes).
[[nodiscard]] u32 items_from_wave_format(const u8* wfx, u32 cb, Items& out);
/// MFCreateWaveFormatExFromMFMediaType: the WAVEFORMATEX(EXTENSIBLE) bytes.
[[nodiscard]] u32 wave_format_from_items(const Items& in, u32 flags, std::vector<u8>& out);
/// KSAUDIO_SPEAKER_* default for @p channels (recorded 1..12).
[[nodiscard]] u32 default_channel_mask(u32 channels);

// ---- video ----------------------------------------------------------------
/// MFInitMediaTypeFromVideoInfoHeader(2): @p subtype may be null.
[[nodiscard]] u32 items_from_video_info(const u8* vih, u32 cb, const MfGuid* subtype, bool v2, Items& out);
/// The arguments of MFCreateVideoMediaTypeFromBitMapInfoHeaderEx after the header.
struct BitmapTypeArgs {
    u32 par_x{0}, par_y{0};
    u32 interlace{0};  ///< MFVideoInterlaceMode
    u64 flags{0};      ///< MFVideoFlags
    u32 fps_n{0}, fps_d{0};
    u32 max_bitrate{0};
};
/// The attribute mf_m7_probe records as the header's biBitCount on every
/// MFCreateVideoMediaTypeFromBitMapInfoHeaderEx type (no SDK name).
inline constexpr MfGuid kMfMtBitmapBitCount =
    mf_guid(0xc496f370, 0x2f8b, 0x4f51, 0xae, 0x46, 0x9c, 0xfc, 0x1b, 0xc8, 0x2a, 0x47);
/// MFCreateVideoMediaTypeFromBitMapInfoHeaderEx: the attributes of @p bmih
/// (@p cb bytes, its colour table included).
[[nodiscard]] u32 items_from_bitmap_info(const u8* bmih, u32 cb, const BitmapTypeArgs& a, Items& out);
/// MFValidateMediaTypeSize(FormatType, pBlock, cbSize).
[[nodiscard]] u32 validate_format_block(const MfGuid& format, const u8* block, u32 cb);
/// MFVideoFlags -> MF_MT_PAN_SCAN_ENABLED / PAD_CONTROL_FLAGS / SOURCE_CONTENT_HINT / DRM_FLAGS.
void put_video_flags(Items& items, u64 flags);
/// MFInitMediaTypeFromMPEG1VideoInfo / MPEG2VideoInfo.
[[nodiscard]] u32 items_from_mpeg_video_info(const u8* info, u32 cb, const MfGuid* subtype, bool mpeg2,
                                             Items& out);
/// MFInitMediaTypeFromMFVideoFormat.
[[nodiscard]] u32 items_from_mf_video_format(const u8* fmt, u32 cb, Items& out);
/// MFCreateMFVideoFormatFromMFMediaType.
void mf_video_format_from_items(const Items& in, std::vector<u8>& out);
/// MFInitVideoFormat / MFInitVideoFormat_RGB (176 bytes).
[[nodiscard]] u32 init_video_format(u32 standard, std::vector<u8>& out);
[[nodiscard]] u32 init_video_format_rgb(u32 width, u32 height, u32 d3dfmt, std::vector<u8>& out);

// ---- AM_MEDIA_TYPE -----------------------------------------------------------
/// An AM_MEDIA_TYPE without its pointers.
struct AmMediaType {
    MfGuid major{};
    MfGuid subtype{};
    u32 fixed_size{0};
    u32 temporal{0};
    u32 sample_size{0};
    MfGuid format_type{};
    std::vector<u8> format;
};
/// MFCreateAMMediaTypeFromMFMediaType / MFInitAMMediaTypeFromMFMediaType.
/// @p stride is IMFVideoMediaType::GetVideoRepresentation's lStride (0:
/// the type's own).
[[nodiscard]] u32 am_from_items(const Items& in, const MfGuid& format_request, i32 stride, AmMediaType& out);
/// MFInitMediaTypeFromAMMediaType.
[[nodiscard]] u32 items_from_am(const AmMediaType& am, Items& out);

// ---- comparison and rates ------------------------------------------------------
/// MFCompareFullToPartialMediaType.
[[nodiscard]] bool compare_full_to_partial(const Items& full, const Items& partial);
/// MFAverageTimePerFrameToFrameRate.
void average_time_to_frame_rate(u64 average, u32& numerator, u32& denominator);
/// MFFrameRateToAverageTimePerFrame.
[[nodiscard]] u64 frame_rate_to_average_time(u32 numerator, u32 denominator);

} // namespace vitreo::winapi::mfconv
