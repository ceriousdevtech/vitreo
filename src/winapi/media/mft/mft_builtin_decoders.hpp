// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_builtin_decoders.hpp
/// @brief The one entry point that hands the built-in decoder MFTs to the
/// transform registry: CLSID_CMSH264DecoderMFT and the packaged HEVC decoder
/// (M2 catalogue name "Vitreo HEVC Video Decoder MFT") to MfVideoDecoderMft;
/// CLSID_MSAACDecMFT, CLSID_CMP3DecMediaObject and CLSID_CMSMPEGAudDecMFT to
/// MfAudioDecoderMft with their profiles.
///
/// Nothing here is guest-visible by itself. Only ctest calls register_builtin_decoders(); the capsule bring-up is
/// its production caller (MfM3Gate.NoProductionCaller pins this). A codec the
/// host cannot decode is still registered, as Windows lists its decoders
/// regardless of hardware, and fails at its first ProcessInput (Deviations
/// table).

#pragma once

#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mft {

void register_builtin_decoders(MfPlatManager& mgr);

}  // namespace vitreo::winapi::mft
