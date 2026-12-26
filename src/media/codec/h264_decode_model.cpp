// SPDX-License-Identifier: LGPL-2.1-only
//
// The Windows H.264 decoder MFT's D3D11-mode decode timing and slice
// occupancy. Sources and recordings: see h264_decode_model.hpp.

#include "media/codec/h264_decode_model.hpp"

#include "media/codec/annexb.hpp"

#include <algorithm>

namespace vitreo::media::codec {

u32 h264_d3d_array_slices(u32 max_dpb_frames, std::optional<u32> min_output_samples) {
    // "min array h264_m7_720 min=6: ... array=13", "min=31: ... array=38",
    // "min=32: ... array=12", "min=4294967295: ... array=12", "min=4: ... array=12".
    const u32 min = min_output_samples && *min_output_samples <= 31 ? *min_output_samples : 0;
    return max_dpb_frames + 2 + std::max(5u, min);
}

void H264PictureParser::reset() {
    m_poc.reset();
    m_open_field = false;
}

void H264PictureParser::parse(std::span<const u8> annexb, u64& next_id, std::vector<Parsed>& out) {
    for (auto nal : split_annexb(annexb)) {
        const u8 t = h264_nal_type(nal);
        if (t == 7) {
            if (auto v = parse_h264_sps(nal)) m_sps[v->id] = *v;
            continue;
        }
        if (t == 8) {
            if (auto v = parse_h264_pps(nal)) m_pps[v->pps_id] = *v;
            continue;
        }
        if (t != 1 && t != 5) continue;
        // 7.3.3: first_mb_in_slice, slice_type, pic_parameter_set_id.
        const std::vector<u8> rbsp = rbsp_of(nal);
        BitReader br(rbsp, 8);
        const u32 first_mb = br.ue();
        (void)br.ue();
        const u32 pps_id = br.ue();
        if (br.overrun() || first_mb != 0) continue;  // not the first slice of a picture
        auto pp = m_pps.find(pps_id);
        if (pp == m_pps.end()) continue;
        auto sp = m_sps.find(pp->second.sps_id);
        if (sp == m_sps.end()) continue;
        auto so = parse_h264_slice_order(nal, sp->second, pp->second);
        if (!so) continue;
        Parsed p;
        p.config = h264_dpb_config(sp->second);
        p.max_dpb_frames = h264_max_dpb_frames(sp->second);
        p.pic.poc = m_poc.next(sp->second, *so);
        p.pic.slice = *so;
        if (so->field_pic && m_open_field && so->bottom_field != m_open_bottom && so->frame_num == m_open_frame_num) {
            p.second_field = true;  // 3.30 complementary field pair: one output
            p.pic.id = m_open_id;
            m_open_field = false;
        } else {
            p.pic.id = next_id++;
            m_open_field = so->field_pic;
            m_open_bottom = so->bottom_field;
            m_open_frame_num = so->frame_num;
            m_open_id = p.pic.id;
        }
        out.push_back(std::move(p));
    }
}

void H264DecodeModel::input(std::span<const u8> annexb) {
    std::vector<H264PictureParser::Parsed> pics;
    m_parser.parse(annexb, m_next_id, pics);
    for (auto& p : pics) m_waiting.push_back(std::move(p));
}

bool H264DecodeModel::needs_decode(bool draining) const {
    return m_outq.empty() && !m_waiting.empty() && (draining || m_waiting.size() > kInputLag);
}

std::set<u64> H264DecodeModel::occupied() const {
    std::set<u64> s(m_outq.begin(), m_outq.end());
    if (m_dpb)
        for (u64 id : m_dpb->held()) s.insert(id);
    return s;
}

void H264DecodeModel::decode_next() {
    if (m_waiting.empty()) return;
    const H264PictureParser::Parsed p = std::move(m_waiting.front());
    m_waiting.pop_front();
    m_max_dpb_frames = p.max_dpb_frames;
    if (!m_dpb) m_dpb.emplace(p.config);
    else if (p.pic.slice.idr && !p.second_field && !(m_dpb->config() == p.config)) m_dpb->configure(p.config);
    std::vector<u64> out;
    m_dpb->decode(p.pic, out);
    for (u64 id : out)
        if (m_outq.empty() || m_outq.back() != id) m_outq.push_back(id);  // a field pair is one output
    m_flushed = false;
}

std::optional<u64> H264DecodeModel::take_output(bool draining) {
    if (m_outq.empty() && draining && m_waiting.empty() && m_dpb && !m_flushed) {
        std::vector<u64> out;
        m_dpb->flush(out);
        m_flushed = true;
        for (u64 id : out)
            if (m_outq.empty() || m_outq.back() != id) m_outq.push_back(id);
    }
    if (m_outq.empty()) return std::nullopt;
    const u64 id = m_outq.front();
    m_outq.pop_front();
    return id;
}

bool H264DecodeModel::empty() const {
    return m_waiting.empty() && m_outq.empty() && (!m_dpb || m_dpb->fullness() == 0);
}

void H264DecodeModel::clear() {
    m_waiting.clear();
    m_outq.clear();
    if (m_dpb) m_dpb->clear();
    m_parser.reset();
    m_flushed = false;
}

void H264DecodeModel::end_drain() {
    if (m_dpb) m_dpb->clear();
    m_parser.reset();
    m_flushed = false;
}

}  // namespace vitreo::media::codec
