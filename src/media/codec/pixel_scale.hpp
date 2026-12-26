// SPDX-License-Identifier: LGPL-2.1-only

/// @file pixel_scale.hpp
/// @brief Separable Lanczos-3 resampling of one float plane: Vitreo's
/// scaling filter for the video processor in system memory (Windows' own
/// filter is not documented). Each output sample is the normalised windowed-sinc sum of the
/// input samples around its centre ((x + 0.5) * in / out - 0.5); the window
/// widens by in / out when shrinking so the filter stays a low-pass. Edges
/// repeat the outermost sample. Weights sum to 1, so flat fields and the
/// mean level are kept.

#pragma once

#include <vitreo/common.hpp>

namespace vitreo::media {

/// Scales src (sw x sh, row stride sw) into dst (dw x dh, row stride dw).
/// Equal sizes copy. All sizes must be non-zero.
void lanczos3_scale(const float* src, u32 sw, u32 sh, float* dst, u32 dw, u32 dh);

}  // namespace vitreo::media
