// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_audio_core.hpp
/// @brief The streaming core of the built-in audio decoder MFTs, shared by
/// the IMFTransform face (all three decoders) and the MP3 decoder's
/// IMediaObject face: input framing, when a frame may be decoded, the
/// decoder delay restored as leading silence, how decoded frames are packed
/// into an output buffer, and the time, duration, discontinuity and
/// INCOMPLETE of each output. No guest memory and no Windows types: the
/// faces read the guest's input and write the guest's buffers.
///
/// The rules, each from the recordings (mf_audio_mft_probe "<C> streaming",
/// "<C> drain flush"; mf_m3_decoder_probe "== MPEG streaming / drain flush",
/// "== AAC more", "== MP3 more"):
///
/// - Framing. AAC raw (payload 0, RAW_AAC1): one input = one access unit.
///   AAC ADTS / LOAS and MPEG audio: a byte stream re-framed from the
///   headers (media/codec AacTransportFramer, MpegAudioFramer), so a frame
///   may arrive split over samples ("split 200") or several per sample ("4
///   frames per sample").
/// - Release. MPEG Layer I/II: a frame is decodable when complete ("MPEG
///   mp2_48s out 0 ... time=0" after AU 0). MP3: after a start or flush the
///   first frame waits until the next frame's header has arrived ("mp3_44s
///   out 0 ... time=261224": output appears after AU 1), then frames are
///   decodable when complete. AAC (raw, ADTS, LOAS): a frame is output once
///   the next frame has arrived, or by a drain ("AAC before END_OF_STREAM:
///   outputs=5" after 6 AUs; the 60th aac_lc48.adts output comes from the
///   drain).
/// - Delay. Windows removes 528 samples of Layer III decoder delay at the
///   start and after a flush and nothing for Layer I/II or AAC ("mp3_44s:
///   frames=45552", "mp2_48s: frames=34560", "aac_he2_48: frames=61440").
///   AudioToolbox removes its own amount and cannot be told not to
///   (media/contracts/audio_decoder.hpp), so the difference is emitted as
///   leading silence: the first decoded frame
///   after a start or flush is padded at its front to (samples per frame -
///   Windows delay). Those samples are the one content deviation.
/// - Packing. AAC: decoded frames while at least the MFT's cbSize (49152
///   bytes) of the buffer is free (mf_m5_fix_probe "== Fix AAC multi-frame":
///   one frame in a cbSize buffer, "aac_lc48.adts out N ... frames=1024";
///   45 in 1 MiB; 41 in the reader's 376840 bytes). MP3: as many whole
///   decoded frames as fit (MP3:
///   "mp3_22m out 0 ... frames=624" = 48 + 576; "mp3_44s out 0 ... 624" then
///   "out 1 ... 1152" when both do not fit 9216 bytes; the DMO's 64 KiB
///   buffer "frames=3552"). A frame larger than the buffer: MF_E_BUFFERTOOSMALL
///   on the MFT face, split at a whole sample frame on the DMO face.
/// - Time: MftAudioTimeModel (LatestInput for MP3 and MPEG, OwnUnit for AAC
///   raw, NextUnitLessDuration for ADTS / LOAS); an output without a time of
///   its own continues the previous one: by its frames (LatestInput, OwnUnit),
///   by the previous output's duration (NextUnitLessDuration: "AAC Float
///   cbSize out 3 ... time=639999" = 3 x 213333). Frames to 100 ns:
///   Nearest (AAC, MP3) or Floor (MPEG,
///   "mp1_44s ... dur=87074"); the duration of an output's own frames
///   (AAC; a packed output sums its frames' own durations, "AAC Float 1MiB
///   out 0 ... dur=9599985" = 45 x 213333) or the difference of the rounded
///   running totals (MP3 "4 frames per sample ... dur=261224 / 261225").
/// - Discontinuity: profile rule (MftAudioDiscontinuity).
/// - INCOMPLETE (MFT_OUTPUT_DATA_BUFFER_INCOMPLETE, DMO_OUTPUT_DATA_BUFFERF_
///   INCOMPLETE), where the profile sets it (MP3, ADTS / LOAS): a complete
///   frame is still buffered after this output, decodable now or waiting for
///   its release, and (with a pack reserve) the output stopped for room ("AAC
///   Float 1MiB out 0 -> ... status=0x0" with frame 45 waiting; "cbSize out
///   44 ... status=0x1000000") ("mp3_44s 4 frames per sample out 0..2" set, "out 3" clear;
///   "split 200 out 0" clear: only part of the next frame is buffered).
/// - Drain releases every waiting frame; it ends at the first take that
///   finds nothing. Flush drops everything and restarts the delay, the MP3
///   sync wait and the timing ("post-flush discontinuity: ...
///   first_time=4440816").
///
/// Threading: none; the owning face serialises every call.

#pragma once

#include <vitreo/common.hpp>
#include "media/codec/aac_config.hpp"
#include "media/codec/mpeg_audio.hpp"
#include "media/contracts/audio_decoder.hpp"
#include "winapi/media/mft/mft_audio_profile.hpp"

#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace vitreo::winapi::inline mft {

/// What the input type says about the stream.
struct MftAudioStream {
    enum class Transport : u8 { Raw, Adts, Loas };
    Transport transport{Transport::Raw};
    /// AAC: the AudioSpecificConfig of MF_MT_USER_DATA, or one built from
    /// the type's rate and channels; empty when only the in-band ADTS / LOAS
    /// headers carry it.
    std::vector<u8> asc;
    u32 rate{0};
    u16 channels{0};
};

/// The output type's PCM format.
struct MftAudioFormat {
    vitreo::media::SampleFormat sample{vitreo::media::SampleFormat::Float32};
    u32 rate{0};
    u16 channels{0};
    u32 block{0};  // bytes per sample frame
    bool operator==(const MftAudioFormat&) const = default;
};

/// One output as taken from the core.
struct MftAudioOutput {
    std::vector<u8> pcm;
    u32 frames{0};
    std::optional<i64> time;
    i64 duration{0};
    bool incomplete{false};
    /// MFSampleExtension_Discontinuity to set (nullopt: leave absent).
    std::optional<u32> discontinuity;
};

class MftAudioCore {
public:
    explicit MftAudioCore(const MftAudioProfile& profile) : m_profile(profile) {}

    /// A new stream description (nullopt: no input type). Drops every
    /// buffered frame and the decoder.
    void set_stream(std::optional<MftAudioStream> s);
    /// A new output format (nullopt: none). A different format drops the
    /// decoder and the decoded frames not yet taken.
    void set_format(std::optional<MftAudioFormat> f);

    /// Input bytes with the sample's time and discontinuity flag.
    void push(std::span<const u8> bytes, std::optional<i64> time, bool discontinuity);

    /// A frame may be output now (decodable or decoded).
    [[nodiscard]] bool output_ready() const;
    /// A complete frame is buffered (INCOMPLETE).
    [[nodiscard]] bool frames_buffered() const;

    enum class Take : u8 { Ok, NeedMoreInput, TooSmall, DecoderFailed };
    /// Decodes the released frames and takes the next output of at most
    /// @p capacity bytes. A decoded frame larger than @p capacity is split at
    /// a whole sample frame when @p split (the DMO face), else TooSmall (the
    /// MFT face: Learn requires a buffer of GetOutputStreamInfo's cbSize).
    /// DecoderFailed: the host decoder refused the stream (@p why names the
    /// step); the frame is dropped.
    [[nodiscard]] Take take(u32 capacity, bool split, MftAudioOutput& out, std::string& why);
    /// Puts back the frames of the last take (its buffer could not be
    /// written), with the timing they had. Ignored after a flush.
    void undo_take();

    void drain() { m_draining = true; }
    [[nodiscard]] bool draining() const { return m_draining; }
    void end_drain() { m_draining = false; }
    void flush();

private:
    struct Unit {  // one access unit / MPEG frame / ADTS or LOAS frame
        std::vector<u8> bytes;
        bool disc{false};
        std::optional<i64> time;  // the input time of the sample it completed in
    };
    struct Chunk {  // one decoded unit
        std::vector<u8> pcm;
        u32 frames{0};
        bool disc{false};
        std::optional<i64> time;  // OwnUnit / NextUnitLessDuration: the output's time
        /// NextUnitLessDuration: the unit's own input time, which starts the
        /// timing when no output has been timed yet ("AAC Float 1MiB out 0 ...
        /// time=0": the first frame of a 46-frame sample at time 0).
        std::optional<i64> own_time;
    };
    struct Timing {
        std::optional<i64> pending, anchor;
        u64 cum{0};       // frames since the anchor
        i64 cum_hns{0};   // OwnFrames: the durations of the outputs since the anchor
        bool disc_carry{false};
    };
    struct Undo {
        u64 generation{0};
        bool valid{false};
        Timing timing;
        std::vector<Chunk> removed;
        bool head_remainder{false};
    };

    [[nodiscard]] MftAudioRelease release_rule() const;
    [[nodiscard]] MftAudioTimeModel time_model() const;
    [[nodiscard]] usize released() const;
    [[nodiscard]] bool header_ready() const;
    void extract();
    [[nodiscard]] bool ensure_decoder(const Unit& u, std::string& why);
    [[nodiscard]] bool payloads(const Unit& u, std::vector<std::vector<u8>>& out);
    [[nodiscard]] bool decode_released(std::string& why);
    [[nodiscard]] i64 hns(u64 frames) const;
    void reset_streaming();

    const MftAudioProfile& m_profile;
    std::optional<MftAudioStream> m_stream;
    std::optional<MftAudioFormat> m_format;

    vitreo::media::codec::MpegAudioFramer m_mpeg;
    std::unique_ptr<vitreo::media::codec::AacTransportFramer> m_transport;
    vitreo::media::codec::LoasMuxState m_loas;
    std::deque<Unit> m_units;
    std::deque<Chunk> m_chunks;
    bool m_disc_next_unit{false};
    std::optional<i64> m_time_next_unit;
    bool m_synced{false};
    bool m_draining{false};

    std::unique_ptr<vitreo::media::IAudioDecoder> m_decoder;
    bool m_decoder_failed{false};
    u32 m_samples_per_unit{0};
    bool m_layer3{false};
    bool m_pad_next{true};

    Timing m_timing;
    Undo m_undo;
    u64 m_generation{0};
};

}  // namespace vitreo::winapi::mft
