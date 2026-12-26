// SPDX-License-Identifier: LGPL-2.1-only

/// @file pcm_converter.hpp
/// @brief PCM to PCM conversion on the host: sample rate, channel matrix and
/// sample format, the engine behind the Audio Resampler DSP
/// (winapi/media/mft/mft_resampler). No Windows types, no guest memory.
///
/// Contract sources: mmreg.h WAVE_FORMAT_PCM / WAVE_FORMAT_IEEE_FLOAT
/// (little-endian interleaved frames; 8-bit samples unsigned with silence
/// 0x80, wider integers signed), ksmedia.h SPEAKER_* (the channel order of a
/// channel mask), Learn "Audio Resampler DSP" (MFPKEY_WMRESAMP_FILTERQUALITY
/// 1..60, MFPKEY_WMRESAMP_CHANNELMTX / IWMResamplerProps::SetUserChannelMtx:
/// one row of input-channel weights per output channel).
///
/// Timing: the converter is zero-latency in content. Output frame j is the
/// signal at input time j * in.rate / out.rate; the frames that need input
/// not yet given are withheld until it arrives or drain() is called (the
/// lookahead, latency_frames()). Every frame convert() and drain() return
/// together after a reset is floor(total input frames * out.rate / in.rate)
/// or, from the host converter's tail, at most one more; callers that need
/// the exact count cap it themselves.

#pragma once

#include <vitreo/common.hpp>

#include <memory>
#include <span>
#include <vector>

namespace vitreo::media {

struct PcmFormat {
    u32 rate{0};
    u16 channels{0};
    u16 bits{0};        // container bits per sample: 8, 16, 24, 32 (integer) or 32 (float)
    u16 valid_bits{0};  // informational (WAVEFORMATEXTENSIBLE wValidBitsPerSample); 0 = bits
    bool is_float{false};
    u32 channel_mask{0};  // 0 = the default layout for the channel count
    [[nodiscard]] u32 block() const { return u32{channels} * bits / 8; }
    bool operator==(const PcmFormat&) const = default;
};

class IPcmConverter {
public:
    virtual ~IPcmConverter() = default;
    /// @p quality: the resampler's filter quality / half filter length
    /// (1..60; larger values are treated as 60). @p matrix: out.channels rows
    /// of in.channels weights, or null for the speaker-mask default
    /// (media/codec/pcm_samples pcm_default_matrix). False when a format is
    /// not one the converter handles.
    [[nodiscard]] virtual bool configure(const PcmFormat& in, const PcmFormat& out, int quality,
                                         const std::vector<float>* matrix) = 0;
    /// Converts whole input frames of @p in, appending the output frames now
    /// available to @p out. Returns the frames appended.
    [[nodiscard]] virtual usize convert(std::span<const u8> in, std::vector<u8>& out) = 0;
    /// Ends the input: appends the withheld frames. The converter is reset
    /// afterwards (the next convert() starts a new signal).
    [[nodiscard]] virtual usize drain(std::vector<u8>& out) = 0;
    /// Drops every withheld frame and the filter state.
    virtual void reset() = 0;
    /// Input frames the converter withholds (its lookahead).
    [[nodiscard]] virtual u32 latency_frames() const = 0;
};

[[nodiscard]] std::unique_ptr<IPcmConverter> make_pcm_converter();

}  // namespace vitreo::media
