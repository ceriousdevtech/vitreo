// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_test_containers.hpp
/// @brief in-tree container files for the demuxer, media-source, resolver and
/// Source Reader tests and for mf_m5_source_probe. Every file is made on the
/// Mac at test time from the M3 elementary streams (mf_test_media.hpp):
/// AVAssetWriter for the M0 recipes (av.mp4, v.mp4, a.m4a, v1080.mp4,
/// clip.3gp: the same writer calls as tools/oracle_probe/mf_m0_media_gen.m
/// write_mp4), iso_bmff_writer for the structures AVAssetWriter cannot
/// express, and spec-written ADTS, MPEG audio (ID3v2.4, Xing/Info + LAME,
/// VBRI) and RIFF WAVE files. Nothing is committed and nothing comes from
/// Windows.

#pragma once

#include "mf_test_media.hpp"

#include <span>
#include <string>
#include <vector>

namespace vitreo::mediatest {

struct ContainerFile {
    std::string name;
    std::vector<u8> bytes;
    /// The generator's description of the file, one fact per line:
    /// ISO BMFF "track id=.. handler=.. timescale=.. entry=.. samples=..
    /// first_dts=.. first_cts_offset=.. elst=<seg,media,rate;...>" per track
    /// and "moov_offset=.. mdat_offset=.. fragments=.." per file; MPEG audio
    /// "id3v2=.. xing=.. vbri=.. frames=.. lame_delay=.. lame_padding=..";
    /// ADTS "adts frames=.. rate=.. channels=.. object_type=.."; WAVE
    /// "fmt_tag=.. channels=.. rate=.. bits=.. block_align=.. data=<offset,size>".
    std::string facts;
};

/// Every file of the mf_m5_source_probe "== Source <file>" list plus
/// gap.mp4 and garbage.bin, generated once per process. Aborts on an
/// unknown name.
[[nodiscard]] const ContainerFile& container(const std::string& name);
[[nodiscard]] std::vector<std::string> container_names();

/// RIFF WAVE (mmreg.h WAVEFORMATEX; WAVEFORMATEXTENSIBLE when
/// @p channel_mask != 0, SubFormat = KSDATAFORMAT_SUBTYPE_PCM / _IEEE_FLOAT
/// by @p format_tag). @p extra is appended after cbSize (ADPCM / MP3
/// format-specific bytes); @p fact_samples != 0 writes a fact chunk.
/// @p odd_chunks inserts an odd-sized LIST chunk (padded per RIFF) before
/// data. A data chunk of odd size is padded.
[[nodiscard]] std::vector<u8> write_wave(u16 format_tag, u16 channels, u32 rate, u16 bits, u16 block_align,
                                         u32 avg_bytes, u32 channel_mask, std::span<const u8> extra,
                                         std::span<const u8> data, u32 fact_samples, bool odd_chunks);

/// IMA ADPCM (IMA "Recommended Practices for Enhancing Digital Audio
/// Compatibility", 1992; Microsoft 4-bit block layout, mono) of @p pcm.
[[nodiscard]] std::vector<u8> ima_adpcm_encode(std::span<const i16> pcm, u16 block_align, u32& samples_per_block);

/// Writes every container to @p dir with <name>.facts beside it.
[[nodiscard]] bool write_containers(const std::string& dir);

}  // namespace vitreo::mediatest
