// SPDX-License-Identifier: LGPL-2.1-only

#include "mpeg_audio_frames.hpp"

#include <cstdio>
#include <cstdlib>

namespace vitreo::mediatest {

namespace {

// bitrate_index tables, kbit/s, index 1..14 (11172-3 2.4.2.3 "bitrate_index";
// 13818-3 2.4.2.3 for the lower sampling frequencies). Index 0 is free format
// and 15 is forbidden; neither is written here.
constexpr u32 kMpeg1L1[15] = {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448};
constexpr u32 kMpeg1L2[15] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384};
constexpr u32 kMpeg1L3[15] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
constexpr u32 kMpeg2L1[15] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256};
constexpr u32 kMpeg2L23[15] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};

// sampling_frequency index 0..2 (11172-3 2.4.2.3; 13818-3 halves them).
constexpr u32 kMpeg1Rates[3] = {44100, 48000, 32000};
constexpr u32 kMpeg2Rates[3] = {22050, 24000, 16000};

[[noreturn]] void die(const char* what, const char* name) {
    std::fprintf(stderr, "mpeg_audio_frames: %s (%s)\n", what, name);
    std::abort();
}

const u32* bitrate_table(u8 version, u8 layer) {
    if (version == 1) return layer == 1 ? kMpeg1L1 : layer == 2 ? kMpeg1L2 : kMpeg1L3;
    return layer == 1 ? kMpeg2L1 : kMpeg2L23;
}

}  // namespace

const std::vector<MpegAudioStreamSpec>& mpeg_audio_specs() {
    static const std::vector<MpegAudioStreamSpec> k = {
        // M0's two Layer III streams (same parameters as mf_m0_mp3_gen.py).
        {"mp3_44s", 1, 3, 44100, 128, false, 40},
        {"mp3_22m", 2, 3, 22050, 32, true, 20},
        // M3 additions.
        {"mp2_48s", 1, 2, 48000, 192, false, 30},
        {"mp1_44s", 1, 1, 44100, 384, false, 30},
        {"mp2_24m", 2, 2, 24000, 64, true, 30},
    };
    return k;
}

u32 mpeg_samples_per_frame(u8 version, u8 layer) {
    if (layer == 1) return 384;
    if (layer == 2) return 1152;
    return version == 1 ? 1152 : 576;
}

EsStream write_mpeg_audio(const MpegAudioStreamSpec& s) {
    const u32* br = bitrate_table(s.version, s.layer);
    int br_idx = -1;
    for (int i = 1; i < 15; ++i)
        if (br[i] == s.kbps) br_idx = i;
    const u32* rates = s.version == 1 ? kMpeg1Rates : kMpeg2Rates;
    int sr_idx = -1;
    for (int i = 0; i < 3; ++i)
        if (rates[i] == s.rate) sr_idx = i;
    if (br_idx < 0 || sr_idx < 0) die("bitrate or sample rate not in the tables", s.name);
    // Layer II restricts MPEG-1 bitrate/mode combinations (11172-3 2.4.2.3
    // "allowed combinations"): 32, 48, 56, 80 kbit/s are single_channel only,
    // 224..384 not single_channel.
    if (s.version == 1 && s.layer == 2) {
        bool mono_only = s.kbps == 32 || s.kbps == 48 || s.kbps == 56 || s.kbps == 80;
        bool stereo_only = s.kbps >= 224;
        if ((mono_only && !s.mono) || (stereo_only && s.mono)) die("Layer II bitrate/mode not allowed", s.name);
    }

    // Frame length in slots (2.4.3.1): Layer I N = 12 * bitrate / fs slots of
    // 4 bytes; Layer II/III N = 144 * bitrate / fs bytes; MPEG-2 LSF Layer III
    // 72 * bitrate / fs (13818-3 2.4.3.1).
    const u32 coeff = s.layer == 1 ? 12 : (s.layer == 3 && s.version == 2) ? 72 : 144;
    const u32 slot = s.layer == 1 ? 4 : 1;
    const u32 samples = mpeg_samples_per_frame(s.version, s.layer);

    EsStream out;
    out.name = s.name;
    u64 rest = 0;
    for (u32 n = 0; n < s.frames; ++n) {
        const u64 num = u64{coeff} * s.kbps * 1000;
        u64 slots = num / s.rate;
        rest += num % s.rate;
        u32 pad = 0;
        if (rest >= s.rate) {
            rest -= s.rate;
            pad = 1;
        }
        const usize size = static_cast<usize>((slots + pad) * slot);
        const u32 version_bits = s.version == 1 ? 0b11 : 0b10;
        const u32 layer_bits = 4 - s.layer;  // '11' Layer I, '10' II, '01' III
        u32 h = 0x7FFu << 21;
        h |= version_bits << 19;
        h |= layer_bits << 17;
        h |= 1u << 16;  // protection_bit: no CRC
        h |= static_cast<u32>(br_idx) << 12;
        h |= static_cast<u32>(sr_idx) << 10;
        h |= pad << 9;
        h |= (s.mono ? 0b11u : 0b00u) << 6;  // single_channel or stereo
        AccessUnit au;
        au.offset = out.bytes.size();
        au.size = size;
        au.pts = au.dts = static_cast<i64>(u64{n} * samples * 10'000'000ull / s.rate);
        au.key = true;
        out.bytes.resize(out.bytes.size() + size, 0);
        u8* f = out.bytes.data() + au.offset;
        f[0] = static_cast<u8>(h >> 24);
        f[1] = static_cast<u8>(h >> 16);
        f[2] = static_cast<u8>(h >> 8);
        f[3] = static_cast<u8>(h);
        out.aus.push_back(au);
    }
    return out;
}

}  // namespace vitreo::mediatest
