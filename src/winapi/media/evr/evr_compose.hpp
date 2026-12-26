// SPDX-License-Identifier: LGPL-2.1-only

/// @file evr_compose.hpp
/// @brief The Enhanced Video Renderer's picture geometry and composition,
/// portable (no guest address, no MF object): where the video goes inside the
/// destination rectangle for each MFVideoAspectRatioMode, the composed
/// client-area image (border colour around the video), and the inverse
/// mapping IMFVideoPositionMapper answers.
///
/// Contract sources: Learn "MFVideoAspectRatioMode" (None: stretch the
/// source rectangle over the destination; PreservePicture: letterbox /
/// pillarbox the picture inside the destination, keeping the picture aspect
/// ratio = source width x PAR numerator : source height x PAR denominator;
/// PreservePixel: correct for the display's pixel aspect ratio;
/// NonLinearStretch: a horizontal stretch that keeps the centre's aspect
/// ratio and stretches progressively more toward the left and right edges),
/// IMFVideoDisplayControl::SetVideoPosition (normalized source rectangle,
/// destination rectangle in client coordinates), SetBorderColor (COLORREF,
/// 0x00bbggrr), "Video Rendering in Media Foundation" (the area of the
/// destination outside the video is painted with the border colour),
/// IMFVideoPositionMapper::MapOutputCoordinateToInputStream (output
/// coordinates normalized to the destination rectangle, input coordinates
/// normalized to the stream's frame), MFVideoFormat_RGB32 (B, G, R, X bytes).
///
/// Vitreo's display has square pixels (every macOS display mode does), so
/// PreservePixel changes nothing beyond PreservePicture's geometry. Learn
/// does not give the non-linear stretch's curve: Vitreo keeps the centre
/// third at the picture aspect ratio and maps the outer thirds with a
/// quadratic that meets the centre with equal slope (documented deviation in
/// the plan: pixels differ, geometry and identity of every other pixel
/// rule do not).

#pragma once

#include <vitreo/common.hpp>

#include <vector>

namespace vitreo::winapi::inline evr {

struct EvrRect {
    i32 l{0}, t{0}, r{0}, b{0};
    [[nodiscard]] i32 width() const { return r - l; }
    [[nodiscard]] i32 height() const { return b - t; }
    [[nodiscard]] bool empty() const { return r <= l || b <= t; }
    friend bool operator==(const EvrRect& a, const EvrRect& b) {
        return a.l == b.l && a.t == b.t && a.r == b.r && a.b == b.b;
    }
};

struct EvrNormRect {
    float l{0}, t{0}, r{1}, b{1};
};

/// MFVideoAspectRatioMode (evr.h): flags.
inline constexpr u32 kMFVideoARMode_None = 0;
inline constexpr u32 kMFVideoARMode_PreservePicture = 0x1;
inline constexpr u32 kMFVideoARMode_PreservePixel = 0x2;
inline constexpr u32 kMFVideoARMode_NonLinearStretch = 0x4;
inline constexpr u32 kMFVideoARMode_Mask = 0x7;

struct EvrLayout {
    EvrRect dest;          ///< the destination rectangle (client coordinates)
    EvrRect video;         ///< where the picture lands, inside dest
    bool nonlinear{false}; ///< NonLinearStretch applies (aspect ratios differ)
    float picture_ar{1};   ///< the source picture's aspect ratio (width / height)
};

/// The layout of a @p native_w x @p native_h frame with pixel aspect ratio
/// @p par_n : @p par_d, source rectangle @p src, into @p dest with
/// @p ar_mode (MFVideoAspectRatioMode flags). A zero PAR counts as 1:1.
[[nodiscard]] EvrLayout evr_layout(i32 native_w, i32 native_h, u32 par_n, u32 par_d, const EvrNormRect& src,
                                   const EvrRect& dest, u32 ar_mode);

/// Composes the client-area image for @p lay: @p out_w x @p out_h =
/// dest's size, RGBA top-down, the border colour (COLORREF @p border) outside
/// the video, the source rectangle @p src of the RGB32 frame (@p w x @p h,
/// @p stride bytes per row, top-down) scaled into the video rectangle
/// (bilinear). An empty dest gives a 0 x 0 image.
void evr_compose(const u8* rgb32, i32 w, i32 h, i32 stride, const EvrNormRect& src, const EvrLayout& lay,
                 u32 border, std::vector<u8>& out_rgba, i32& out_w, i32& out_h);

/// IMFVideoPositionMapper: the stream-normalized input point under the
/// destination-normalized output point (@p x_out, @p y_out). False when the
/// layout has no video area. Points outside the video map outside [0, 1].
[[nodiscard]] bool evr_map_position(const EvrLayout& lay, const EvrNormRect& src, float x_out, float y_out,
                                    float& x_in, float& y_in);

// ---- IMFVideoProcessor processing on the mixed picture -------------------
//
// Contract sources: dxva2api.h DXVA2_DeinterlaceTech_* and
// DXVA2_NoiseFilterTech_*; Learn "DXVA2_DeinterlaceTech" (BOBLineReplicate:
// the missing lines repeat the line above; BOBVerticalStretch: the missing
// lines are the average of the lines above and below; PixelAdaptive: a
// per-pixel choice between weaving and interpolating, by the motion seen),
// Learn "DXVA2_NoiseFilterTech" (MosquitoNoise: removes the ringing around
// edges), "DXVA2_Filter_*" / DXVA2_FilterValues (Level 0 = no filtering).
// The mixer advertises NumBackwardRefSamples = NumForwardRefSamples = 0
// (recorded caps), so PixelAdaptive sees only the current frame: motion is
// the second field disagreeing with the first field's lines around it
// (combing). The pixels are B, G, R, A, w x h, tightly packed.

/// DXVA2_DeinterlaceTech_* (dxva2api.h).
inline constexpr u32 kDXVA2_DeinterlaceTech_BOBLineReplicate = 0x1;
inline constexpr u32 kDXVA2_DeinterlaceTech_BOBVerticalStretch = 0x2;
inline constexpr u32 kDXVA2_DeinterlaceTech_PixelAdaptive = 0x40;
/// DXVA2_NoiseFilterTech_MosquitoNoise (dxva2api.h).
inline constexpr u32 kDXVA2_NoiseFilterTech_MosquitoNoise = 0x10;

/// Turns a woven interlaced frame into a progressive one showing its first
/// field (the bottom one when @p bottom_first): the kept field's rows never
/// change, the other field's rows are rebuilt by @p technique. Technique 0
/// (a progressive device) or one not listed above leaves the frame woven.
void evr_deinterlace(std::vector<u8>& px, i32 w, i32 h, u32 technique, bool bottom_first);

/// Mosquito noise reduction: each pixel moves toward the mean of its 3x3
/// neighbours that lie on its side of any edge (luma within a fixed
/// threshold), by @p luma_level for Y' and @p chroma_level for Cb / Cr
/// (DXVA2_Fixed32 levels as fractions, 0 = off). Edges keep their values.
void evr_noise_filter(std::vector<u8>& px, i32 w, i32 h, double luma_level, double chroma_level);

} // namespace vitreo::winapi::evr
