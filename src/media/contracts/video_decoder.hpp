// SPDX-License-Identifier: LGPL-2.1-only

/// @file video_decoder.hpp
/// @brief Host-neutral video decoder contract. No Apple
/// and no Windows types: winapi/media/mft drives it, media/apple implements
/// it on VideoToolbox.
///
/// Pictures carry the coded geometry and colour description exactly as the
/// bitstream codes them (H.264 7.3.2.1.1 / E.1.1, HEVC 7.3.2.2.1 / E.2.1,
/// code points of Rec. ITU-T H.273); mapping them to Media Foundation
/// attributes is the MFT's job.
///
/// Threading: decode / drain / flush / set_* come from one thread at a time.
/// next_output / output_due / held / push_front may run concurrently with
/// them on another thread (an MFT's ProcessOutput waits for a picture with
/// no MFT lock held while ProcessInput decodes). The host decoder's
/// callback thread only touches the implementation's internal queue.

#pragma once

#include <vitreo/common.hpp>

#include <memory>
#include <optional>
#include <span>
#include <string>

namespace vitreo::media {

enum class VideoCodec : u8 { H264, Hevc };

/// As coded; 2 = "unspecified" for primaries / transfer / matrix (H.273).
struct ColorDescription {
    bool signal_type_present{false}, full_range{false}, description_present{false};
    u8 primaries{2}, transfer{2}, matrix{2};
    std::optional<u8> chroma_loc_top;
    bool operator==(const ColorDescription&) const = default;
};

struct PictureFormat {
    /// H.264: PicWidthInMbs*16 x FrameHeightInMbs*16; HEVC: pic_*_in_luma_samples.
    u32 coded_width{0}, coded_height{0};
    /// The cropping / conformance window, luma samples.
    u32 crop_left{0}, crop_top{0}, display_width{0}, display_height{0};
    u32 sar_num{1}, sar_den{1};
    u8 bit_depth{8};  // luma
    u8 chroma_format_idc{1};
    bool progressive{true};
    ColorDescription color;
    bool operator==(const PictureFormat&) const = default;
};

/// A decoded 4:2:0 biplanar picture (NV12 / P010 layout), read-only.
class DecodedImage {
public:
    virtual ~DecodedImage() = default;
    /// 0 = luma, 1 = interleaved CbCr.
    [[nodiscard]] virtual const u8* plane(u32 i) const = 0;
    [[nodiscard]] virtual u32 pitch(u32 i) const = 0;
    /// Luma samples (the coded width / height the host decoder produced).
    [[nodiscard]] virtual u32 width() const = 0;
    [[nodiscard]] virtual u32 height() const = 0;
    /// 1, or 2 with the value in the high bits (P010 layout).
    [[nodiscard]] virtual u8 bytes_per_sample() const = 0;
    /// The host GPU surface the picture lives in (an IOSurfaceRef on macOS),
    /// valid while this image lives; null when it has none. Opaque here: no
    /// host type crosses media/contracts.
    [[nodiscard]] virtual void* native_surface() const { return nullptr; }
    /// The surface's global id (IOSurfaceGetID on macOS), 0 when none.
    [[nodiscard]] virtual u64 surface_id() const { return 0; }
    /// The luma extent the surface's memory holds: width() / height() plus the
    /// extended pixels the host decoder padded to (CVPixelBufferGetExtendedPixels
    /// right / bottom), i.e. the coded size when the host decoder keeps it.
    [[nodiscard]] virtual u32 surface_extent_width() const { return width(); }
    [[nodiscard]] virtual u32 surface_extent_height() const { return height(); }
};

struct DecodedPicture {
    i64 pts{0};
    i64 duration{0};
    bool has_pts{false}, has_duration{false};
    u64 input_index{0};
    PictureFormat format;
    std::shared_ptr<const DecodedImage> image;
    bool corrupt{false};  // the host decoder reported damage but produced an image
    /// H.264: MaxDpbFrames of the active SPS (A.3.1 item h); 0 for HEVC.
    u32 max_dpb_frames{0};
};

struct VideoInput {
    std::span<const u8> annexb;  // one access unit, Annex B
    i64 pts{0}, dts{0}, duration{0};
    bool has_pts{false}, has_dts{false}, has_duration{false}, discontinuity{false};
    u64 index{0};
};

enum class DecodeStatus : u8 {
    Accepted,
    SkippedUntilRandomAccess,  // no random-access point since creation / flush / drain
    NoParameterSets,           // no active SPS/PPS(/VPS) for the slices
    BadData,                   // unparsable parameter sets or AU
    Unsupported,               // the host decoder cannot decode this stream at all
};

class IVideoDecoder {
public:
    virtual ~IVideoDecoder() = default;
    /// Reorder depth 0 (pictures due as soon as decoded).
    virtual void set_low_latency(bool on) = 0;
    /// Parameter sets delivered outside the stream (MF_MT_MPEG_SEQUENCE_HEADER).
    virtual void set_out_of_band_parameter_sets(std::span<const u8> annexb) = 0;
    [[nodiscard]] virtual DecodeStatus decode(const VideoInput& in) = 0;
    /// The next due picture; with wait, blocks for a picture that is due by
    /// count but still with the host decoder (never for one not submitted).
    [[nodiscard]] virtual std::optional<DecodedPicture> next_output(bool wait_in_flight) = 0;
    /// next_output(true) would return a picture.
    [[nodiscard]] virtual bool output_due() const = 0;
    /// Pictures in flight plus queued.
    [[nodiscard]] virtual usize held() const = 0;
    /// Undo one next_output: the picture becomes the next due again.
    virtual void push_front(DecodedPicture p) = 0;
    /// Every submitted picture becomes due; a random-access point is required next.
    virtual void drain() = 0;
    /// Drops everything; a random-access point is required next.
    virtual void flush() = 0;
    /// After DecodeStatus::Unsupported: what the host decoder refused
    /// (status and size), for the caller's UNIMPLEMENTED log line.
    [[nodiscard]] virtual std::string unsupported_reason() const = 0;
};

[[nodiscard]] std::unique_ptr<IVideoDecoder> create_video_decoder(VideoCodec codec);
[[nodiscard]] bool video_decoder_available(VideoCodec codec, u8 bit_depth);

}  // namespace vitreo::media
