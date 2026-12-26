// SPDX-License-Identifier: LGPL-2.1-only

/// @file mpeg_audio_frames.hpp
/// @brief Silent MPEG audio frames written from the spec (macOS ships no MPEG
/// audio encoder): ISO/IEC 11172-3 2.4.1 (MPEG-1 Layer I/II/III) and
/// ISO/IEC 13818-3 (MPEG-2 lower sampling frequencies).
///
/// Each frame is the 32-bit header (protection_bit 1, no CRC) followed by
/// zero bits. Zero bits decode to silence in every layer: Layer I/II all
/// bit allocations 0 (2.4.1.5 / 2.4.1.6: no scale factors, no samples);
/// Layer III main_data_begin 0 and every granule's part2_3_length and
/// global_gain 0 (2.4.1.7). The padding bit carries the fractional slot so
/// the average bitrate is exact (2.4.3.1).

#pragma once

#include "mf_test_media.hpp"

namespace vitreo::mediatest {

struct MpegAudioStreamSpec {
    const char* name;
    u8 version;  // 1 = MPEG-1, 2 = MPEG-2 LSF
    u8 layer;    // 1, 2, 3
    u32 rate;
    u32 kbps;
    bool mono;
    u32 frames;
};

const std::vector<MpegAudioStreamSpec>& mpeg_audio_specs();

/// Builds the stream; aborts on a spec the tables cannot express.
[[nodiscard]] EsStream write_mpeg_audio(const MpegAudioStreamSpec& s);

/// Samples per frame (11172-3 2.4.3.1; 13818-3 halves Layer III).
[[nodiscard]] u32 mpeg_samples_per_frame(u8 version, u8 layer);

}  // namespace vitreo::mediatest
