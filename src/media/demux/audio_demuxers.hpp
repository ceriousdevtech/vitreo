// SPDX-License-Identifier: LGPL-2.1-only

/// @file audio_demuxers.hpp
/// @brief The elementary-stream and RIFF audio demuxers: ADTS (ISO/IEC
/// 13818-7 6.2), MPEG audio (ISO/IEC 11172-3 / 13818-3 frames, ID3v2.3/2.4,
/// ID3v1, APEv2, Xing / Info + LAME, VBRI) and RIFF WAVE (mmreg.h
/// WAVEFORMAT / WAVEFORMATEX / WAVEFORMATEXTENSIBLE).
///
/// Packets: ADTS and MPEG audio deliver one frame per packet (an ADTS frame
/// with its header: the in-box source's type is MF_MT_AAC_PAYLOAD_TYPE 1);
/// the MF source groups them the way Windows does (mf_m5_source_probe:
/// ADTS up to 1 s per sample, MPEG audio up to 0.5 s). WAVE delivers the
/// recorded spans directly: block-aligned 0.1 s of data per packet, times
/// bytes * 10^7 / nAvgBytesPerSec ("== Source pcm16.wav": len=17640
/// dur=1000000; ima_adpcm.wav len=1024 dur=922522).

#pragma once

#include "media/contracts/demuxer.hpp"

namespace vitreo::media::demux {

[[nodiscard]] DemuxStatus open_adts(IByteSource& src, std::unique_ptr<IDemuxer>& out);
[[nodiscard]] DemuxStatus open_mpeg_audio(IByteSource& src, std::unique_ptr<IDemuxer>& out);
[[nodiscard]] DemuxStatus open_wave(IByteSource& src, std::unique_ptr<IDemuxer>& out);

/// Size of an ID3v2 tag at @p at (header, body, footer), 0 when none.
[[nodiscard]] u64 id3v2_size(IByteSource& src, u64 at);

}  // namespace vitreo::media::demux
