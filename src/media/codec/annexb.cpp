// SPDX-License-Identifier: LGPL-2.1-only

#include "media/codec/annexb.hpp"

namespace vitreo::media::codec {

std::vector<std::span<const u8>> split_annexb(std::span<const u8> s) {
    // B.2: a NAL unit runs from after a 0x000001 start code prefix to the next
    // 0x000000 / 0x000001 sequence (zero_byte and trailing_zero_8bits are not
    // part of it).
    std::vector<std::span<const u8>> out;
    const usize n = s.size();
    usize i = 0;
    usize start = SIZE_MAX;
    auto close = [&](usize end) {
        while (end > start && s[end - 1] == 0) --end;
        if (start != SIZE_MAX && end > start) out.push_back(s.subspan(start, end - start));
    };
    while (i + 3 <= n) {
        if (s[i] == 0 && s[i + 1] == 0 && s[i + 2] == 1) {
            if (start != SIZE_MAX) close(i);
            i += 3;
            start = i;
            continue;
        }
        ++i;
    }
    if (start != SIZE_MAX) close(n);
    return out;
}

std::vector<u8> annexb_to_length_prefixed(std::span<const u8> stream, u8 length_size, bool hevc,
                                          const std::function<bool(u8)>& keep) {
    std::vector<u8> out;
    if (length_size != 1 && length_size != 2 && length_size != 4) return out;
    const u64 limit = length_size == 4 ? 0xFFFFFFFFull : (1ull << (8 * length_size)) - 1;
    for (auto nal : split_annexb(stream)) {
        const u8 t = hevc ? hevc_nal_type(nal) : h264_nal_type(nal);
        if (keep && !keep(t)) continue;
        if (nal.size() > limit) return {};
        for (int b = length_size - 1; b >= 0; --b) out.push_back(static_cast<u8>(nal.size() >> (8 * b)));
        out.insert(out.end(), nal.begin(), nal.end());
    }
    return out;
}

std::vector<u8> rbsp_of(std::span<const u8> nal) {
    // 7.3.1: emulation_prevention_three_byte follows every 0x0000 inside the
    // NAL unit payload.
    std::vector<u8> out;
    out.reserve(nal.size());
    int zeros = 0;
    for (u8 b : nal) {
        if (zeros >= 2 && b == 3) {
            zeros = 0;
            continue;
        }
        out.push_back(b);
        zeros = b == 0 ? zeros + 1 : 0;
    }
    return out;
}

u32 BitReader::u(u32 n) {
    u32 v = 0;
    for (u32 i = 0; i < n; ++i) {
        if (m_bit >= m_data.size() * 8) {
            m_overrun = true;
            return 0;
        }
        v = (v << 1) | ((m_data[m_bit >> 3] >> (7 - (m_bit & 7))) & 1u);
        ++m_bit;
    }
    return v;
}

u32 BitReader::ue() {
    u32 zeros = 0;
    while (true) {
        if (m_overrun) return 0;
        if (u(1)) break;
        if (++zeros > 31) {
            m_overrun = true;
            return 0;
        }
    }
    if (zeros == 0) return 0;
    const u64 v = (1ull << zeros) - 1 + u(zeros);
    if (v > 0xFFFFFFFEull) {
        m_overrun = true;
        return 0;
    }
    return static_cast<u32>(v);
}

i32 BitReader::se() {
    const u32 k = ue();
    return (k & 1) ? static_cast<i32>((k + 1) / 2) : -static_cast<i32>(k / 2);
}

void BitReader::skip(usize n) {
    if (bits_left() < n) {
        m_bit = m_data.size() * 8;
        m_overrun = true;
        return;
    }
    m_bit += n;
}

bool BitReader::more_rbsp_data() const {
    // The last 1 bit of the RBSP is rbsp_stop_one_bit.
    usize last = SIZE_MAX;
    for (usize i = m_data.size(); i-- > 0;) {
        if (m_data[i]) {
            for (u32 b = 0; b < 8; ++b)
                if ((m_data[i] >> b) & 1) {
                    last = i * 8 + (7 - b);
                    break;
                }
            break;
        }
    }
    return last != SIZE_MAX && m_bit < last;
}

}  // namespace vitreo::media::codec
