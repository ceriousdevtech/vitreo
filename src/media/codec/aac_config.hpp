// SPDX-License-Identifier: LGPL-2.1-only

/// @file aac_config.hpp
/// @brief MPEG-4 audio configuration and transport framing:
/// AudioSpecificConfig (ISO/IEC 14496-3 1.6.2.1, GASpecificConfig 4.4.1,
/// program_config_element 4.4.1.1, backward-compatible SBR/PS signalling
/// 1.6.5.2), ADTS (ISO/IEC 13818-7 6.2 / 14496-3 1.A.2), LOAS/LATM
/// (14496-3 1.7.3), the ES_Descriptor decoder cookie (ISO/IEC 14496-1
/// 7.2.6.5) and channel_configuration to WAVE speaker masks (14496-3
/// Table 1.19, ksmedia.h SPEAKER_*).

#pragma once

#include <vitreo/common.hpp>

#include <optional>
#include <span>
#include <vector>

namespace vitreo::media::codec {

struct AudioSpecificConfig {
    /// The core audio object type (2 = AAC LC); 5 / 29 never appear here,
    /// they set sbr / ps.
    u8 object_type{0};
    u32 sample_rate{0};  // core rate
    u8 channel_configuration{0};
    /// Channels of a program_config_element when channel_configuration is 0.
    u16 pce_channels{0};
    bool sbr{false}, ps{false};
    /// true: SBR/PS signalled by audioObjectType 5/29 first (hierarchical);
    /// false with sbr: by the 0x2B7 / 0x548 sync extensions after the core.
    bool hierarchical{false};
    std::optional<u32> extension_rate;  // the SBR output rate
    u32 frame_length{1024};             // 1024 or 960 (GASpecificConfig frameLengthFlag)
    bool depends_on_core_coder{false};
    bool extension_flag{false};
    bool operator==(const AudioSpecificConfig&) const = default;
};

/// samplingFrequencyIndex table (Table 1.18); 0 for reserved indices.
[[nodiscard]] u32 aac_sample_rate(u32 index);
/// The index of a rate in Table 1.18, or 15 (escape).
[[nodiscard]] u32 aac_sample_rate_index(u32 rate);

/// Parses a byte-aligned AudioSpecificConfig. Non-GA object types (anything
/// whose config this parser cannot delimit) give nullopt.
[[nodiscard]] std::optional<AudioSpecificConfig> parse_asc(std::span<const u8> bytes);
/// Writes the config back (escape sample rate when not in Table 1.18).
/// PCE configs (channel_configuration 0) cannot be rebuilt: empty.
[[nodiscard]] std::vector<u8> build_asc(const AudioSpecificConfig& c);

struct AdtsHeader {
    u8 id{0};       // 1 = MPEG-2, 0 = MPEG-4
    u8 profile{0};  // profile_ObjectType: object type - 1
    u8 sr_index{0};
    u8 channel_config{0};
    u32 frame_length{0};  // header + payload
    u32 buffer_fullness{0};
    bool crc{false};
    u8 raw_blocks{1};  // number_of_raw_data_blocks_in_frame + 1
    u32 header_size{7};
};
/// Parses the 7 (or 9 with CRC) byte header at the start of the span.
[[nodiscard]] std::optional<AdtsHeader> parse_adts(std::span<const u8> bytes);
/// The raw_data_block payloads of one complete ADTS frame (6.2.2:
/// raw_data_block_position with CRC for several blocks; several blocks
/// without CRC cannot be delimited and give nullopt).
[[nodiscard]] std::optional<std::vector<std::span<const u8>>> adts_payloads(std::span<const u8> frame,
                                                                            const AdtsHeader& h);
/// An AudioSpecificConfig equivalent to an ADTS header.
[[nodiscard]] AudioSpecificConfig asc_from_adts(const AdtsHeader& h);

/// The StreamMuxConfig state an AudioMuxElement with useSameStreamMux 1 reuses.
struct LoasMuxState {
    std::optional<AudioSpecificConfig> config;
    u32 num_sub_frames{0};
};

/// Every AudioSyncStream in the span (1.7.3): the payloads of each
/// AudioMuxElement(1), with state updated from each StreamMuxConfig.
/// Supported: audioMuxVersion 0 or 1 with audioMuxVersionA 0, one program,
/// one layer, frameLengthType 0. Anything else, a bad sync, a truncated
/// element, or useSameStreamMux before any config gives nullopt.
[[nodiscard]] std::optional<std::vector<std::vector<u8>>> loas_payloads(std::span<const u8> bytes,
                                                                       LoasMuxState& state);

/// Reassembles ADTS frames (13818-7 6.2: syncword 0xFFF, frame_length) or
/// LOAS AudioSyncStream elements (14496-3 1.7.3: syncword 0x2B7,
/// audioMuxLengthBytes) from input split at any byte. Bytes that do not
/// start a parsable header are skipped one at a time.
class AacTransportFramer {
public:
    enum class Kind : u8 { Adts, Loas };
    explicit AacTransportFramer(Kind k) : m_kind(k) {}
    void push(std::span<const u8> bytes);
    /// The next complete frame (header included), or nullopt.
    [[nodiscard]] std::optional<std::vector<u8>> next_frame();
    /// True when the buffered bytes start with the next frame's header.
    [[nodiscard]] bool header_ready() const;
    void reset();

private:
    /// The frame length at m_pos, or 0 when the bytes there are no header
    /// (std::nullopt when more bytes are needed to tell).
    [[nodiscard]] std::optional<u32> length_at(usize pos) const;
    Kind m_kind;
    std::vector<u8> m_buf;
    usize m_pos{0};
};

/// The ES_Descriptor (tag 3) holding DecoderConfigDescriptor (tag 4,
/// objectTypeIndication 0x40, streamType 5 audio) and DecoderSpecificInfo
/// (tag 5) = asc: the magic cookie form AudioToolbox's AAC decoder takes.
[[nodiscard]] std::vector<u8> es_descriptor_cookie(std::span<const u8> asc);

struct ChannelMap {
    u32 wave_mask{0};
    /// WAVE output channel k carries AAC channel order[k].
    std::vector<u8> order;
};
/// channel_configuration 1-7, 11, 12, 14; 0 (PCE) and others nullopt.
[[nodiscard]] std::optional<ChannelMap> aac_channel_map(u8 channel_configuration);
/// Channel count of channel_configuration (Table 1.19), 0 when unknown.
[[nodiscard]] u16 aac_channel_count(u8 channel_configuration);

}  // namespace vitreo::media::codec
