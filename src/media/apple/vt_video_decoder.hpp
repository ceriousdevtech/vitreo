// SPDX-License-Identifier: LGPL-2.1-only

/// @file vt_video_decoder.hpp
/// @brief Test hooks of the VideoToolbox IVideoDecoder (vt_video_decoder.mm).
/// The decoder itself is reached through media/contracts/video_decoder.hpp.

#pragma once

#include <vitreo/common.hpp>

namespace vitreo::media::apple {

/// VideoToolbox output callbacks that arrived for a decoder already being
/// destroyed (must stay 0: the destructor waits for and invalidates the
/// session before freeing callback state).
[[nodiscard]] u64 vt_late_callbacks();

/// CVPixelBufferLockBaseAddress calls made by decoded pictures, process-wide
/// (a picture locks its pixel buffer only when its planes are read; M4's
/// zero-copy D3D11 path must leave this unchanged).
[[nodiscard]] u64 vt_cpu_locks();

}  // namespace vitreo::media::apple
