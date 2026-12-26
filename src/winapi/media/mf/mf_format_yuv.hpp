// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_format_yuv.hpp
/// @brief evr.dll MFIsFormatYUV.
///
/// Contract sources: Learn MFIsFormatYUV (mfapi.h: "Not every YUV format
/// is recognized by this function"); and the winoracle recording
/// mf_m6_session_probe{64,32}.expected section == Small exports:
///  - MFIsFormatYUV is TRUE for exactly the FOURCCs of k_yuv_fourccs among
///    the probe's candidates (no numeric D3DFORMAT 0..1000 is), FALSE for
///    every other value.

#pragma once

#include <vitreo/common.hpp>

namespace vitreo::winapi::inline mf {

/// MFIsFormatYUV(DWORD Format): TRUE (1) or FALSE (0).
[[nodiscard]] u32 mf_is_format_yuv(u32 format);

}  // namespace vitreo::winapi::mf
