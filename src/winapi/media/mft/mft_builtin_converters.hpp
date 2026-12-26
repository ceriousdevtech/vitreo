// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_builtin_converters.hpp
/// @brief Registers Vitreo's converter MFTs (the Audio Resampler DSP; the
/// Color Converter DSP and the Video Processor MFT as they land) as host
/// classes of the M2 transform registry, under the CLSIDs the catalogue
/// (mf_transform_catalogue.cpp) lists. Before M7 only ctest calls it (nothing
/// guest-visible changes).

#pragma once

#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mft {

void register_builtin_converters(MfPlatManager& mgr);

}  // namespace vitreo::winapi::mft
