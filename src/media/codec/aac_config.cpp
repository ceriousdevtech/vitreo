// SPDX-License-Identifier: LGPL-2.1-only

#include "media/codec/aac_config.hpp"

#include "media/codec/annexb.hpp"

namespace vitreo::media::codec {

namespace {

constexpr u32 kRates[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};

// ksmedia.h SPEAKER_* masks.
constexpr u32 FL = 0x1, FR = 0x2, FC = 0x4, LFE = 0x8, BL = 0x10, BR = 0x20, BC = 0x100, SL = 0x200, SR = 0x400,
              TFL = 0x1000, TFR = 0x4000;

class BitWriter {
public:
    void put(u32 v, u32 n) {
        for (u32 i = n; i-- > 0;) {
            if (m_bit % 8 == 0) m_out.push_back(0);
            if ((v >> i) & 1) m_out.back() |= static_cast<u8>(0x80 >> (m_bit % 8));
            ++m_bit;
        }
    }
    std::vector<u8> take() { return std::move(m_out); }

private:
    std::vector<u8> m_out;
    usize m_bit{0};
};

// 1.6.2.1 GetAudioObjectType().
u32 read_aot(BitReader& b) {
    u32 aot = b.u(5);
    if (aot == 31) aot = 32 + b.u(6);
    return aot;
}

// samplingFrequencyIndex with the 24-bit escape.
bool read_rate(BitReader& b, u32& rate) {
    const u32 idx = b.u(4);
    if (idx == 0xF) {
        rate = b.u(24);
        return rate != 0 && !b.overrun();
    }
    rate = aac_sample_rate(idx);
    return rate != 0;
}

void write_rate(BitWriter& w, u32 rate) {
    const u32 idx = aac_sample_rate_index(rate);
    w.put(idx, 4);
    if (idx == 0xF) w.put(rate, 24);
}

bool is_ga(u32 aot) {
    switch (aot) {
        case 1: case 2: case 3: case 4: case 6: case 7:
        case 17: case 19: case 20: case 21: case 22: case 23:
            return true;
        default:
            return false;
    }
}

bool is_er(u32 aot) { return aot == 17 || (aot >= 19 && aot <= 27) || aot == 39; }

// 4.4.1.1 program_config_element(); alignment is relative to the start of
// the AudioSpecificConfig.
bool parse_pce(BitReader& b, usize asc_start, u16& channels) {
    b.u(4);  // element_instance_tag
    b.u(2);  // object_type
    b.u(4);  // sampling_frequency_index
    const u32 front = b.u(4), side = b.u(4), back = b.u(4), lfe = b.u(2), assoc = b.u(3), cc = b.u(4);
    if (b.flag()) b.u(4);  // mono_mixdown
    if (b.flag()) b.u(4);  // stereo_mixdown
    if (b.flag()) b.u(3);  // matrix_mixdown_idx, pseudo_surround_enable
    u32 n = 0;
    for (u32 i = 0; i < front + side + back; ++i) {
        n += b.flag() ? 2 : 1;  // *_element_is_cpe
        b.u(4);                 // *_element_tag_select
    }
    n += lfe;
    b.skip(4 * lfe);
    b.skip(4 * assoc);
    b.skip(5 * cc);
    const usize rel = b.position() - asc_start;
    if (rel % 8) b.skip(8 - rel % 8);  // byte_alignment()
    const u32 comment = b.u(8);
    b.skip(8 * comment);
    channels = static_cast<u16>(n);
    return !b.overrun() && n > 0;
}

// 4.4.1 GASpecificConfig().
bool parse_ga(BitReader& b, usize asc_start, u32 aot, AudioSpecificConfig& c) {
    c.frame_length = b.flag() ? 960 : 1024;
    c.depends_on_core_coder = b.flag();
    if (c.depends_on_core_coder) b.u(14);  // coreCoderDelay
    c.extension_flag = b.flag();
    if (c.channel_configuration == 0 && !parse_pce(b, asc_start, c.pce_channels)) return false;
    if (aot == 6 || aot == 20) b.u(3);  // layerNr
    if (c.extension_flag) {
        if (aot == 22) {
            b.u(5);   // numOfSubFrame
            b.u(11);  // layer_length
        }
        if (aot == 17 || aot == 19 || aot == 20 || aot == 23) b.u(3);  // resilience flags
        b.u(1);                                                         // extensionFlag3
    }
    return !b.overrun();
}

// 1.6.2.1 AudioSpecificConfig(). end_bit bounds bits_to_decode() for the
// backward-compatible extension; SIZE_MAX = unknown length (no extension).
bool parse_asc_bits(BitReader& b, usize end_bit, AudioSpecificConfig& c) {
    const usize start = b.position();
    u32 aot = read_aot(b);
    u32 rate = 0;
    if (!read_rate(b, rate)) return false;
    c.sample_rate = rate;
    c.channel_configuration = static_cast<u8>(b.u(4));
    u32 ext_aot = 0;
    if (aot == 5 || aot == 29) {
        ext_aot = 5;
        c.sbr = true;
        c.ps = aot == 29;
        c.hierarchical = true;
        u32 ext_rate = 0;
        if (!read_rate(b, ext_rate)) return false;
        c.extension_rate = ext_rate;
        aot = read_aot(b);
        if (aot == 22) b.u(4);  // extensionChannelConfiguration
    }
    if (b.overrun() || !is_ga(aot)) return false;
    c.object_type = static_cast<u8>(aot);
    if (!parse_ga(b, start, aot, c)) return false;
    if (is_er(aot)) {
        const u32 ep = b.u(2);
        if (ep == 2 || ep == 3) return false;  // ErrorProtectionSpecificConfig not supported
    }
    auto bits_to_decode = [&]() -> usize {
        return end_bit == SIZE_MAX || b.position() >= end_bit ? 0 : end_bit - b.position();
    };
    if (ext_aot != 5 && bits_to_decode() >= 16) {
        const u32 sync = b.u(11);
        if (sync == 0x2B7) {
            ext_aot = read_aot(b);
            if (ext_aot == 5) {
                c.sbr = b.flag();
                if (c.sbr) {
                    u32 ext_rate = 0;
                    if (!read_rate(b, ext_rate)) return false;
                    c.extension_rate = ext_rate;
                    if (bits_to_decode() >= 12) {
                        if (b.u(11) == 0x548) c.ps = b.flag();
                    }
                }
            } else if (ext_aot == 22) {
                c.sbr = b.flag();
                if (c.sbr) {
                    u32 ext_rate = 0;
                    if (!read_rate(b, ext_rate)) return false;
                    c.extension_rate = ext_rate;
                }
                b.u(4);  // extensionChannelConfiguration
            }
        }
    }
    return !b.overrun();
}

// LatmGetValue() (1.7.3 Table 1.44).
u32 latm_value(BitReader& b) {
    const u32 bytes = b.u(2);
    u32 v = 0;
    for (u32 i = 0; i <= bytes; ++i) v = (v << 8) | b.u(8);
    return v;
}

void put_descr(std::vector<u8>& out, u8 tag, const std::vector<u8>& body) {
    out.push_back(tag);
    // Expandable size (14496-1 8.3.3): 7 bits per byte, high bit = more.
    u32 n = static_cast<u32>(body.size());
    u8 tmp[4];
    int k = 0;
    do {
        tmp[k++] = static_cast<u8>(n & 0x7F);
        n >>= 7;
    } while (n && k < 4);
    for (int i = k - 1; i >= 0; --i) out.push_back(static_cast<u8>(tmp[i] | (i ? 0x80 : 0)));
    out.insert(out.end(), body.begin(), body.end());
}

}  // namespace

u32 aac_sample_rate(u32 index) { return index < 13 ? kRates[index] : 0; }

u32 aac_sample_rate_index(u32 rate) {
    for (u32 i = 0; i < 13; ++i)
        if (kRates[i] == rate) return i;
    return 15;
}

std::optional<AudioSpecificConfig> parse_asc(std::span<const u8> bytes) {
    if (bytes.size() < 2) return std::nullopt;
    BitReader b(bytes);
    AudioSpecificConfig c;
    if (!parse_asc_bits(b, bytes.size() * 8, c)) return std::nullopt;
    return c;
}

std::vector<u8> build_asc(const AudioSpecificConfig& c) {
    if (c.channel_configuration == 0) return {};
    BitWriter w;
    auto put_aot = [&](u32 aot) {
        if (aot >= 31) {
            w.put(31, 5);
            w.put(aot - 32, 6);
        } else {
            w.put(aot, 5);
        }
    };
    if (c.sbr && c.hierarchical) {
        put_aot(c.ps ? 29 : 5);
        write_rate(w, c.sample_rate);
        w.put(c.channel_configuration, 4);
        write_rate(w, c.extension_rate.value_or(c.sample_rate * 2));
        put_aot(c.object_type);
    } else {
        put_aot(c.object_type);
        write_rate(w, c.sample_rate);
        w.put(c.channel_configuration, 4);
    }
    w.put(c.frame_length == 960 ? 1 : 0, 1);
    w.put(0, 1);  // dependsOnCoreCoder
    w.put(0, 1);  // extensionFlag
    if (c.sbr && !c.hierarchical) {
        w.put(0x2B7, 11);
        put_aot(5);
        w.put(1, 1);
        write_rate(w, c.extension_rate.value_or(c.sample_rate * 2));
        if (c.ps) {
            w.put(0x548, 11);
            w.put(1, 1);
        }
    }
    return w.take();
}

std::optional<AdtsHeader> parse_adts(std::span<const u8> p) {
    if (p.size() < 7) return std::nullopt;
    BitReader b(p.first(std::min<usize>(p.size(), 9)));
    if (b.u(12) != 0xFFF) return std::nullopt;
    AdtsHeader h;
    h.id = static_cast<u8>(b.u(1));
    if (b.u(2) != 0) return std::nullopt;  // layer
    const bool protection_absent = b.flag();
    h.profile = static_cast<u8>(b.u(2));
    h.sr_index = static_cast<u8>(b.u(4));
    b.u(1);  // private_bit
    h.channel_config = static_cast<u8>(b.u(3));
    b.u(1);  // original_copy
    b.u(1);  // home
    b.u(1);  // copyright_identification_bit
    b.u(1);  // copyright_identification_start
    h.frame_length = b.u(13);
    h.buffer_fullness = b.u(11);
    h.raw_blocks = static_cast<u8>(b.u(2) + 1);
    h.crc = !protection_absent;
    if (h.sr_index > 12) return std::nullopt;
    if (h.id == 1 && h.profile == 3) return std::nullopt;  // 13818-7 Table 31 reserved profile
    h.header_size = 7;
    if (h.crc) h.header_size += h.raw_blocks == 1 ? 2u : 2u * (h.raw_blocks - 1u) + 2u;
    if (h.frame_length < h.header_size) return std::nullopt;
    return h;
}

std::optional<std::vector<std::span<const u8>>> adts_payloads(std::span<const u8> frame, const AdtsHeader& h) {
    if (frame.size() < h.frame_length) return std::nullopt;
    std::vector<std::span<const u8>> out;
    const auto body = frame.subspan(h.header_size, h.frame_length - h.header_size);
    if (h.raw_blocks == 1) {
        // With CRC the 2-byte adts_error_check precedes the block (6.2.1).
        out.push_back(body);
        return out;
    }
    if (!h.crc) return std::nullopt;
    // adts_header_error_check: raw_data_block_position[1..n-1], offsets from
    // the first raw_data_block; each block ends with a 2-byte CRC.
    std::vector<u32> pos{0};
    for (u32 i = 1; i < h.raw_blocks; ++i) pos.push_back((u32{frame[7 + 2 * (i - 1)]} << 8) | frame[8 + 2 * (i - 1)]);
    pos.push_back(static_cast<u32>(body.size()));
    for (usize i = 0; i + 1 < pos.size(); ++i) {
        if (pos[i + 1] < pos[i] + 2 || pos[i + 1] > body.size()) return std::nullopt;
        out.push_back(body.subspan(pos[i], pos[i + 1] - pos[i] - 2));
    }
    return out;
}

AudioSpecificConfig asc_from_adts(const AdtsHeader& h) {
    AudioSpecificConfig c;
    c.object_type = static_cast<u8>(h.profile + 1);
    c.sample_rate = aac_sample_rate(h.sr_index);
    c.channel_configuration = h.channel_config;
    return c;
}

std::optional<std::vector<std::vector<u8>>> loas_payloads(std::span<const u8> bytes, LoasMuxState& state) {
    std::vector<std::vector<u8>> out;
    usize at = 0;
    while (at < bytes.size()) {
        if (bytes.size() - at < 3) return std::nullopt;
        const u32 hdr = (u32{bytes[at]} << 16) | (u32{bytes[at + 1]} << 8) | bytes[at + 2];
        if ((hdr >> 13) != 0x2B7) return std::nullopt;
        const u32 len = hdr & 0x1FFF;
        if (bytes.size() - at - 3 < len) return std::nullopt;
        const auto element = bytes.subspan(at + 3, len);
        at += 3 + len;
        BitReader b(element);
        u32 num_sub_frames = 0;
        if (!b.flag()) {  // useSameStreamMux == 0: StreamMuxConfig()
            const u32 version = b.u(1);
            const u32 version_a = version ? b.u(1) : 0;
            if (version_a) return std::nullopt;
            if (version) latm_value(b);  // taraBufferFullness
            b.u(1);                      // allStreamsSameTimeFraming
            num_sub_frames = b.u(6);
            if (b.u(4) != 0) return std::nullopt;  // numProgram: one program
            if (b.u(3) != 0) return std::nullopt;  // numLayer: one layer
            AudioSpecificConfig c;
            if (version == 0) {
                if (!parse_asc_bits(b, SIZE_MAX, c)) return std::nullopt;
            } else {
                const u32 asc_len = latm_value(b);
                const usize start = b.position();
                if (!parse_asc_bits(b, start + asc_len, c)) return std::nullopt;
                const usize used = b.position() - start;
                if (used > asc_len) return std::nullopt;
                b.skip(asc_len - used);  // fillBits
            }
            if (b.u(3) != 0) return std::nullopt;  // frameLengthType 0 only
            b.u(8);                                // latmBufferFullness
            if (b.flag()) {                        // otherDataPresent
                if (version) {
                    latm_value(b);
                } else {
                    bool esc = true;
                    while (esc && !b.overrun()) {
                        esc = b.flag();
                        b.u(8);
                    }
                }
            }
            if (b.flag()) b.u(8);  // crcCheckPresent / crcCheckSum
            if (b.overrun()) return std::nullopt;
            state.config = c;
            state.num_sub_frames = num_sub_frames;
        } else if (!state.config) {
            return std::nullopt;
        } else {
            num_sub_frames = state.num_sub_frames;
        }
        // PayloadLengthInfo / PayloadMux for each subframe (1.7.3 Table 1.45 / 1.46).
        for (u32 f = 0; f <= num_sub_frames; ++f) {
            u32 n = 0;
            for (;;) {
                const u32 tmp = b.u(8);
                n += tmp;
                if (tmp != 255 || b.overrun()) break;
            }
            if (b.overrun() || b.bits_left() < usize{n} * 8) return std::nullopt;
            std::vector<u8> payload(n);
            for (u32 i = 0; i < n; ++i) payload[i] = static_cast<u8>(b.u(8));
            out.push_back(std::move(payload));
        }
    }
    return out;
}

// ---- AacTransportFramer ------------------------------------------------------

void AacTransportFramer::push(std::span<const u8> bytes) {
    if (m_pos > 0 && m_pos == m_buf.size()) {
        m_buf.clear();
        m_pos = 0;
    } else if (m_pos > 65536) {
        m_buf.erase(m_buf.begin(), m_buf.begin() + static_cast<std::ptrdiff_t>(m_pos));
        m_pos = 0;
    }
    m_buf.insert(m_buf.end(), bytes.begin(), bytes.end());
}

std::optional<u32> AacTransportFramer::length_at(usize pos) const {
    const usize avail = m_buf.size() - pos;
    const u8* p = m_buf.data() + pos;
    if (m_kind == Kind::Adts) {
        // adts_fixed_header + adts_variable_header: 7 bytes (6.2.1).
        if (avail < 2) return std::nullopt;
        if (p[0] != 0xFF || (p[1] & 0xF6) != 0xF0) return 0u;  // syncword, layer '00'
        if (avail < 7) return std::nullopt;
        const auto h = parse_adts(std::span<const u8>(p, std::min<usize>(avail, 9)));
        return h ? h->frame_length : 0u;
    }
    // AudioSyncStream(): syncword 0x2B7 (11 bits), audioMuxLengthBytes (13
    // bits), then that many bytes of AudioMuxElement(1) (1.7.3, Table 1.42).
    if (avail < 2) return std::nullopt;
    if (p[0] != 0x56 || (p[1] & 0xE0) != 0xE0) return 0u;
    if (avail < 3) return std::nullopt;
    const u32 len = (u32{p[1] & 0x1Fu} << 8) | p[2];
    return len ? 3 + len : 0u;
}

std::optional<std::vector<u8>> AacTransportFramer::next_frame() {
    while (m_pos < m_buf.size()) {
        const auto len = length_at(m_pos);
        if (!len) return std::nullopt;
        if (*len == 0) {
            ++m_pos;
            continue;
        }
        if (m_buf.size() - m_pos < *len) return std::nullopt;
        std::vector<u8> f(m_buf.begin() + static_cast<std::ptrdiff_t>(m_pos),
                          m_buf.begin() + static_cast<std::ptrdiff_t>(m_pos + *len));
        m_pos += *len;
        return f;
    }
    return std::nullopt;
}

bool AacTransportFramer::header_ready() const {
    if (m_pos >= m_buf.size()) return false;
    const auto len = length_at(m_pos);
    return len && *len != 0;
}

void AacTransportFramer::reset() {
    m_buf.clear();
    m_pos = 0;
}

std::vector<u8> es_descriptor_cookie(std::span<const u8> asc) {
    std::vector<u8> dsi;
    put_descr(dsi, 0x05, std::vector<u8>(asc.begin(), asc.end()));  // DecSpecificInfoTag
    std::vector<u8> dcd = {0x40,        // objectTypeIndication: Audio ISO/IEC 14496-3
                           (5 << 2) | 1,  // streamType 5 (AudioStream), upStream 0, reserved 1
                           0, 0, 0,     // bufferSizeDB
                           0, 0, 0, 0,  // maxBitrate
                           0, 0, 0, 0};  // avgBitrate
    dcd.insert(dcd.end(), dsi.begin(), dsi.end());
    std::vector<u8> es = {0, 0, 0};  // ES_ID, streamDependenceFlag/URL_Flag/OCRstreamFlag/streamPriority
    put_descr(es, 0x04, dcd);        // DecoderConfigDescrTag
    put_descr(es, 0x06, {0x02});     // SLConfigDescrTag, predefined 2 (MP4 files)
    std::vector<u8> out;
    put_descr(out, 0x03, es);  // ES_DescrTag
    return out;
}

std::optional<ChannelMap> aac_channel_map(u8 cc) {
    // AAC channel order per configuration (14496-3 Table 1.19, element
    // order: SCE center, CPE pairs front-to-back, LFE last) mapped to the
    // WAVEFORMATEXTENSIBLE order (ksmedia.h: speakers in ascending mask bit
    // order). Configurations 1, 2, 6 are pinned by recordings; the others
    // follow the same positional rule.
    switch (cc) {
        case 1: return ChannelMap{FC, {0}};
        case 2: return ChannelMap{FL | FR, {0, 1}};
        case 3: return ChannelMap{FL | FR | FC, {1, 2, 0}};                        // C L R
        case 4: return ChannelMap{FL | FR | FC | BC, {1, 2, 0, 3}};               // C L R Cs
        case 5: return ChannelMap{FL | FR | FC | BL | BR, {1, 2, 0, 3, 4}};       // C L R Ls Rs
        case 6: return ChannelMap{FL | FR | FC | LFE | BL | BR, {1, 2, 0, 5, 3, 4}};  // C L R Ls Rs LFE
        case 7:  // C, L/R, outer L/R, Ls/Rs, LFE
            return ChannelMap{FL | FR | FC | LFE | BL | BR | SL | SR, {1, 2, 0, 7, 5, 6, 3, 4}};
        case 11:  // C L R Ls Rs Cs LFE
            return ChannelMap{FL | FR | FC | LFE | BC | SL | SR, {1, 2, 0, 6, 5, 3, 4}};
        case 12:  // C L R Ls Rs Lsr Rsr LFE
            return ChannelMap{FL | FR | FC | LFE | BL | BR | SL | SR, {1, 2, 0, 7, 5, 6, 3, 4}};
        case 14:  // C L R Ls Rs LFE Lvh Rvh
            return ChannelMap{FL | FR | FC | LFE | BL | BR | TFL | TFR, {1, 2, 0, 5, 3, 4, 6, 7}};
        default: return std::nullopt;
    }
}

u16 aac_channel_count(u8 cc) {
    switch (cc) {
        case 1: case 2: case 3: case 4: case 5: case 6: return cc;
        case 7: return 8;
        case 11: return 7;
        case 12: return 8;
        case 13: return 24;
        case 14: return 8;
        default: return 0;
    }
}

}  // namespace vitreo::media::codec
