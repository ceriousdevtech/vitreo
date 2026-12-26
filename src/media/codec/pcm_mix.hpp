// SPDX-License-Identifier: LGPL-2.1-only

/// @file pcm_mix.hpp
/// @brief Interleaved PCM channel-count conversion and sample-format
/// conversion for decoders whose output channel count differs from the
/// stream's (a mono MPEG stream decoded to stereo, a stereo MP3 decoded to
/// mono, 5.1 AAC decoded to stereo).
///
/// Contract sources: ITU-R BS.775 (the stereo downmix of a multichannel
/// signal: L' = L + 0.7071 C + 0.7071 Ls, R' = R + 0.7071 C + 0.7071 Rs,
/// LFE omitted), ksmedia.h SPEAKER_* bit positions (the WAVE channel order
/// of the input), mmreg.h WAVE_FORMAT_PCM (8-bit samples are unsigned with
/// silence 0x80, 16-bit samples signed), IEEE 754 float samples in
/// [-1.0, 1.0].

#pragma once

#include <vitreo/common.hpp>

#include <span>
#include <vector>

namespace vitreo::media::codec {

/// Mixes @p frames interleaved float frames of @p in_mask (WAVE speaker
/// mask, @p in_channels set bits; 0 means the default order for the count:
/// 1 front centre, 2 front left/right) to @p out_channels (1 or 2, or equal
/// to @p in_channels, which copies). Mono to stereo duplicates; stereo to
/// mono averages; more than two channels downmix to stereo by BS.775, then
/// average for mono. The result is scaled so a full-scale input in every
/// channel stays within [-1, 1]. Returns false for an unsupported pair
/// (out_channels > 2 and != in_channels).
[[nodiscard]] bool pcm_mix_float(std::span<const float> in, u32 frames, u16 in_channels, u32 in_mask,
                                 u16 out_channels, std::vector<float>& out);

enum class PcmFormat : u8 { U8, S16, F32 };
/// Float samples to @p f, clamped to [-1, 1] (S16: v * 32767 rounded; U8:
/// v * 127 rounded + 128), appended to @p out.
void pcm_from_float(std::span<const float> in, PcmFormat f, std::vector<u8>& out);

}  // namespace vitreo::media::codec
