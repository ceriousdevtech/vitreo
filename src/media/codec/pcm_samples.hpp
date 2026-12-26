// SPDX-License-Identifier: LGPL-2.1-only

/// @file pcm_samples.hpp
/// @brief Interleaved PCM sample formats to and from 32-bit float, and
/// channel matrices: the portable half of media::IPcmConverter.
///
/// Contract sources: mmreg.h WAVE_FORMAT_PCM (8-bit unsigned, silence 0x80;
/// 16-, 24- and 32-bit signed little-endian, full scale 2^(n-1)),
/// WAVE_FORMAT_IEEE_FLOAT (32-bit IEEE 754, full scale 1.0), ksmedia.h
/// SPEAKER_* bit positions (the order of the channels a mask names), ITU-R
/// BS.775 (the stereo downmix, media/codec/pcm_mix).
///
/// Integer to float divides by 2^(n-1), float to integer multiplies by
/// 2^(n-1), rounds to nearest and clamps to [-2^(n-1), 2^(n-1) - 1], so a
/// PCM8 / PCM16 / PCM24 sample survives a round trip exactly.

#pragma once

#include <vitreo/common.hpp>
#include "media/contracts/pcm_converter.hpp"

#include <span>
#include <vector>

namespace vitreo::media::codec {

/// Appends the samples of the whole frames of @p in as floats.
void pcm_unpack(std::span<const u8> in, const media::PcmFormat& f, std::vector<float>& out);
/// Appends @p in (interleaved, f.channels per frame) packed as @p f.
void pcm_pack(std::span<const float> in, const media::PcmFormat& f, std::vector<u8>& out);

/// The default out.channels x in.channels matrix (row per output channel):
/// equal layouts copy; a channel present in both masks is copied; mono to
/// more channels goes to the front centre when the output has one, else to
/// front left and right; any input to mono or stereo is the BS.775 mix of
/// pcm_mix_float; other output channels stay silent.
[[nodiscard]] std::vector<float> pcm_default_matrix(const media::PcmFormat& in, const media::PcmFormat& out);
/// Applies @p m (out_ch rows of in_ch weights) to @p frames frames.
void pcm_apply_matrix(std::span<const float> in, u32 frames, u16 in_ch, u16 out_ch, const std::vector<float>& m,
                      std::vector<float>& out);

/// The speaker mask of @p ch channels Windows assumes without one
/// (KSAUDIO_SPEAKER_MONO / STEREO / QUAD / 5POINT1 / 7POINT1 ...).
[[nodiscard]] u32 pcm_default_mask(u16 ch);

}  // namespace vitreo::media::codec
