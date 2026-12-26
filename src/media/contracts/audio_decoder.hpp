// SPDX-License-Identifier: LGPL-2.1-only

/// @file audio_decoder.hpp
/// @brief Host-neutral audio decoder contract. No
/// Apple and no Windows types; media/apple implements it on AudioConverter.

#pragma once

#include <vitreo/common.hpp>

#include <memory>
#include <span>
#include <string>
#include <vector>

namespace vitreo::media {

enum class AudioCodec : u8 { Aac, MpegLayer1, MpegLayer2, MpegLayer3 };
enum class SampleFormat : u8 { Pcm8, Pcm16, Float32 };

struct AudioDecoderConfig {
    AudioCodec codec{AudioCodec::Aac};
    /// MPEG audio: the stream's rate and channels. AAC: taken from the
    /// AudioSpecificConfig (these are ignored).
    u32 sample_rate{0};
    u16 channels{0};
    std::vector<u8> audio_specific_config;  // AAC only (ISO/IEC 14496-3 1.6.2.1)
    SampleFormat output{SampleFormat::Float32};
    /// A stream of more than two channels: the WAVE speaker mask of the
    /// decoded order (ksmedia.h SPEAKER_*); decoded channel k is the k-th
    /// set bit (the output order unless output_channels downmixes).
    u32 wave_channel_mask{0};
    /// Output channels: 0 = the stream's own. 1 or 2 when the stream has
    /// another count: mono duplicated to stereo, stereo averaged to mono,
    /// more channels downmixed (media/codec/pcm_mix, ITU-R BS.775).
    u16 output_channels{0};
};

/// Threading: one caller at a time.
class IAudioDecoder {
public:
    virtual ~IAudioDecoder() = default;
    /// One raw access unit (AAC raw_data_block, or one whole MPEG audio
    /// frame); appends the interleaved PCM the host decoder yields for it.
    /// AudioToolbox removes its own decoder delay from the start of the
    /// stream and after each reset(), and the trim cannot be disabled
    /// (kAudioConverterPrimeMethod is not supported by these decoders):
    /// MPEG Layer III 529 samples, Layer I/II 241, HE-AAC / HE-AAC v2 962
    /// (SBR) output samples; AAC-LC nothing.
    /// A packet that fails to decode returns false and appends nothing.
    [[nodiscard]] virtual bool decode(std::span<const u8> packet, std::vector<u8>& pcm, u32& frames) = 0;
    /// AudioConverterReset: drops decoder state (the next packet starts a
    /// new stream).
    virtual void reset() = 0;
    /// HE-AAC: the SBR rate.
    [[nodiscard]] virtual u32 output_rate() const = 0;
    [[nodiscard]] virtual u16 output_channels() const = 0;
    [[nodiscard]] virtual u32 bytes_per_frame() const = 0;
};

/// nullptr when the host decoder refuses the configuration; error names
/// the step and OSStatus.
[[nodiscard]] std::unique_ptr<IAudioDecoder> create_audio_decoder(const AudioDecoderConfig& cfg, std::string& error);

}  // namespace vitreo::media
