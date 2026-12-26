// SPDX-License-Identifier: LGPL-2.1-only
//
// H.264 Annex C.4 DPB with 8.2.5 reference marking. Sources: see
// h264_dpb.hpp. Section numbers are ITU-T H.264 (08/2021).

#include "media/codec/h264_dpb.hpp"

#include <algorithm>

namespace vitreo::media::codec {

H264DpbConfig h264_dpb_config(const H264Sps& sps) {
    H264DpbConfig c;
    const u32 size = sps.max_dec_frame_buffering ? *sps.max_dec_frame_buffering : h264_max_dpb_frames(sps);
    c.dpb_size = std::max(size, 1u);
    c.max_num_ref_frames = sps.max_num_ref_frames;
    c.log2_max_frame_num = sps.log2_max_frame_num;
    c.gaps_in_frame_num_allowed = sps.gaps_in_frame_num_allowed;
    return c;
}

bool H264Dpb::Buffer::used() const {
    for (const Field& x : f)
        if (x.present && (x.ref() || x.output)) return true;
    return false;
}

i64 H264Dpb::frame_num_wrap(const Buffer& b, u32 cur_frame_num) const {
    // 8.2.4.1 (8-27).
    return b.frame_num > cur_frame_num ? i64{b.frame_num} - i64{max_frame_num()} : i64{b.frame_num};
}

bool H264Dpb::full() const {
    // The DPB has dpb_size frame buffers; the ones not in m_buffers are empty.
    return m_buffers.size() >= m_config.dpb_size;
}

void H264Dpb::drop_unused() {
    // C.4.4 / C.4.5.3: a frame buffer whose pictures are neither needed for
    // output nor used for reference is emptied.
    std::erase_if(m_buffers, [](const Buffer& b) { return !b.used(); });
}

bool H264Dpb::bump(std::vector<u64>& out) {
    // C.4.5.3: the picture (frame, complementary field pair or non-paired
    // field) with the smallest PicOrderCnt of all those needed for output.
    Buffer* best = nullptr;
    i64 best_poc = 0;
    for (Buffer& b : m_buffers) {
        for (const Field& x : b.f) {
            if (!x.present || !x.output) continue;
            if (best == nullptr || x.poc < best_poc) {
                best = &b;
                best_poc = x.poc;
            }
        }
    }
    if (best == nullptr) return false;
    Field* order[2] = {&best->f[0], &best->f[1]};
    if (order[1]->poc < order[0]->poc) std::swap(order[0], order[1]);
    for (Field* x : order) {
        if (!x->present || !x->output) continue;
        if (out.empty() || out.back() != x->id || !best->frame) out.push_back(x->id);
        x->output = false;
    }
    drop_unused();
    return true;
}

void H264Dpb::sliding_window() {
    // 8.2.5.3: when numShortTerm + numLongTerm == Max(max_num_ref_frames, 1)
    // (frames, complementary field pairs and non-paired fields count once),
    // the short-term one with the smallest FrameNumWrap is marked unused.
    // FrameNumWrap orders by decoding order whatever the current frame_num.
    u32 shorts = 0, longs = 0;
    for (const Buffer& b : m_buffers) {
        if (b.any_short()) ++shorts;
        else if (b.any_long()) ++longs;
    }
    const u32 limit = std::max(m_config.max_num_ref_frames, 1u);
    if (shorts == 0 || shorts + longs < limit) return;
    Buffer* oldest = nullptr;
    for (Buffer& b : m_buffers) {
        if (!b.any_short()) continue;
        if (oldest == nullptr || frame_num_wrap(b, m_wrap_base) < frame_num_wrap(*oldest, m_wrap_base)) oldest = &b;
    }
    for (Field& x : oldest->f) x.short_ref = false;
}

void H264Dpb::unmark_long_idx(u32 idx, const Buffer* keep_pair_of) {
    for (Buffer& b : m_buffers) {
        if (&b == keep_pair_of || !b.any_long() || b.long_term_frame_idx != idx) continue;
        for (Field& x : b.f) x.long_ref = false;
    }
}

void H264Dpb::adaptive_marking(const H264DpbPicture& p, std::optional<u32>& current_long_idx) {
    const H264SliceOrder& s = p.slice;
    const bool field = s.field_pic;
    const u32 par = s.bottom_field ? 1 : 0;
    const i64 cur_pic_num = field ? 2 * i64{s.frame_num} + 1 : i64{s.frame_num};
    // 8.2.4.1: PicNum / LongTermPicNum of field x of b (frames: of the frame).
    const auto pic_num = [&](const Buffer& b, u32 x) {
        const i64 w = frame_num_wrap(b, s.frame_num);
        return field ? 2 * w + (x == par ? 1 : 0) : w;
    };
    const auto long_pic_num = [&](const Buffer& b, u32 x) {
        const i64 i = b.long_term_frame_idx;
        return field ? 2 * i + (x == par ? 1 : 0) : i;
    };
    // The short-term picture picNumX: a frame / complementary pair whose
    // fields are both short-term (frame decoding), or one field.
    const auto find_short = [&](i64 pic_num_x, Buffer*& buf, u32& fld) {
        for (Buffer& b : m_buffers) {
            for (u32 x = 0; x < 2; ++x) {
                if (!b.f[x].present || !b.f[x].short_ref || pic_num(b, x) != pic_num_x) continue;
                if (!field && !(b.f[0].short_ref && b.f[1].short_ref)) continue;
                buf = &b;
                fld = x;
                return true;
            }
        }
        return false;
    };
    // The pair the current (second) field belongs to.
    const Buffer* own = m_open_field >= 0 ? &m_buffers[static_cast<usize>(m_open_field)] : nullptr;
    for (const H264SliceOrder::Mmco& op : s.mmco) {
        switch (op.op) {
            case 1: {  // 8.2.5.4.1
                Buffer* b = nullptr;
                u32 x = 0;
                if (!find_short(cur_pic_num - (i64{op.difference_of_pic_nums_minus1} + 1), b, x)) break;
                if (field) b->f[x].short_ref = false;
                else b->f[0].short_ref = b->f[1].short_ref = false;
                break;
            }
            case 2:  // 8.2.5.4.2
                for (Buffer& b : m_buffers) {
                    for (u32 x = 0; x < 2; ++x) {
                        if (!b.f[x].present || !b.f[x].long_ref || long_pic_num(b, x) != op.long_term_pic_num) continue;
                        if (field) b.f[x].long_ref = false;
                        else if (b.f[0].long_ref && b.f[1].long_ref) b.f[0].long_ref = b.f[1].long_ref = false;
                    }
                }
                break;
            case 3: {  // 8.2.5.4.3
                Buffer* b = nullptr;
                u32 x = 0;
                if (!find_short(cur_pic_num - (i64{op.difference_of_pic_nums_minus1} + 1), b, x)) break;
                const u32 idx = op.long_term_frame_idx;
                for (Buffer& o : m_buffers) {
                    if (!o.any_long() || o.long_term_frame_idx != idx) continue;
                    // A long-term frame or pair with that index goes; a
                    // long-term field goes unless it is the other field of
                    // picNumX's own frame.
                    const bool whole = o.f[0].long_ref == o.f[0].present && o.f[1].long_ref == o.f[1].present &&
                                       o.f[0].present && o.f[1].present;
                    if (whole || &o != b) o.f[0].long_ref = o.f[1].long_ref = false;
                }
                if (field) {
                    b->f[x].short_ref = false;
                    b->f[x].long_ref = true;
                } else {
                    for (Field& f : b->f) {
                        f.short_ref = false;
                        f.long_ref = true;
                    }
                }
                b->long_term_frame_idx = idx;
                break;
            }
            case 4:  // 8.2.5.4.4
                if (op.max_long_term_frame_idx_plus1 == 0) m_max_long_term_frame_idx.reset();
                else m_max_long_term_frame_idx = op.max_long_term_frame_idx_plus1 - 1;
                for (Buffer& b : m_buffers) {
                    if (b.any_long() && (!m_max_long_term_frame_idx || b.long_term_frame_idx > *m_max_long_term_frame_idx))
                        b.f[0].long_ref = b.f[1].long_ref = false;
                }
                break;
            case 5:  // 8.2.5.4.5
                for (Buffer& b : m_buffers)
                    for (Field& f : b.f) f.short_ref = f.long_ref = false;
                m_max_long_term_frame_idx.reset();
                break;
            case 6:  // 8.2.5.4.6
                // Another frame / pair / field with that index goes (not the
                // first field of the current pair).
                unmark_long_idx(op.long_term_frame_idx, field ? own : nullptr);
                current_long_idx = op.long_term_frame_idx;
                break;
            default:
                break;
        }
    }
}

void H264Dpb::gaps(const H264SliceOrder& s, std::vector<u64>& out) {
    // 8.2.5.2 / C.4.2: frame_num neither PrevRefFrameNum nor the next one,
    // with gaps allowed: "non-existing" frames for each skipped value, marked
    // by the sliding window, never output, stored with bumping.
    if (!m_config.gaps_in_frame_num_allowed) return;
    const u32 max = max_frame_num();
    if (s.frame_num == m_prev_ref_frame_num || s.frame_num == (m_prev_ref_frame_num + 1) % max) return;
    for (u32 n = (m_prev_ref_frame_num + 1) % max; n != s.frame_num; n = (n + 1) % max) {
        m_wrap_base = n;
        sliding_window();
        drop_unused();
        while (full() && bump(out)) {
        }
        Buffer b;
        b.frame = true;
        b.non_existing = true;
        b.frame_num = n;
        for (Field& f : b.f) {
            f.present = true;
            f.short_ref = true;
            f.id = kNonExisting;
        }
        m_buffers.push_back(b);
        m_prev_ref_frame_num = n;
    }
}

void H264Dpb::decode(const H264DpbPicture& p, std::vector<u64>& out) {
    const H264SliceOrder& s = p.slice;
    const bool ref = s.nal_ref_idc != 0;
    const u32 par = s.bottom_field ? 1 : 0;
    m_wrap_base = s.frame_num;

    // The second field of a complementary field pair: the previous picture
    // was its first field (opposite parity, same frame_num, both reference
    // or both non-reference), and this one is not an IDR picture.
    i32 pair = -1;
    bool pair_immediate = false;
    if (s.field_pic && !s.idr && m_open_field != kNoField && m_open_ref == ref && m_open_frame_num == s.frame_num &&
        m_open_parity != par) {
        if (m_open_field == kImmediateField) pair_immediate = true;
        else pair = m_open_field;
    }
    m_open_field = kNoField;

    std::optional<u32> current_long_idx;
    if (pair < 0 && !pair_immediate) {
        if (s.idr) {
            // 8.2.5.1 / C.4.4: every reference picture unused; the DPB emptied,
            // by bumping unless no_output_of_prior_pics_flag.
            for (Buffer& b : m_buffers)
                for (Field& f : b.f) f.short_ref = f.long_ref = false;
            if (!s.no_output_of_prior_pics) {
                while (bump(out)) {
                }
            }
            m_buffers.clear();
            m_max_long_term_frame_idx = s.long_term_reference ? std::optional<u32>{0} : std::nullopt;
        } else {
            gaps(s, out);
            m_wrap_base = s.frame_num;
            if (ref) {
                if (s.adaptive_marking) adaptive_marking(p, current_long_idx);
                else sliding_window();
            }
            drop_unused();
            if (s.mmco5) {
                // C.4.4: operation 5 empties the DPB by bumping
                // (no_output_of_prior_pics_flag inferred 0).
                while (bump(out)) {
                }
                m_buffers.clear();
            }
        }
    } else if (ref && s.adaptive_marking && pair >= 0) {
        // 8.2.5.1: a second reference field with its own marking operations;
        // without them it simply joins its first field (8.2.5.3).
        m_open_field = pair;  // adaptive_marking's "own pair"
        adaptive_marking(p, current_long_idx);
        m_open_field = kNoField;
    }

    Field cur;
    cur.present = true;
    cur.output = true;
    cur.id = p.id;
    cur.poc = p.poc;
    if (ref) {
        if (s.idr) cur.long_ref = s.long_term_reference;
        else cur.long_ref = current_long_idx.has_value();
        cur.short_ref = !cur.long_ref;
    }
    const u32 frame_num = s.mmco5 ? 0 : s.frame_num;  // 7.4.3: after operation 5, frame_num is 0
    if (ref) m_prev_ref_frame_num = frame_num;

    if (pair >= 0) {
        // C.4.5.1 / C.4.5.2: stored in its first field's frame buffer.
        Buffer& b = m_buffers[static_cast<usize>(pair)];
        b.f[par] = cur;
        if (cur.long_ref && current_long_idx) b.long_term_frame_idx = *current_long_idx;
        drop_unused();
        return;
    }
    if (pair_immediate) {
        // Its first field was output without being stored (C.4.5.2): so is it.
        out.push_back(p.id);
        return;
    }

    Buffer b;
    b.frame = !s.field_pic;
    b.frame_num = frame_num;
    if (cur.long_ref) b.long_term_frame_idx = s.idr ? 0 : current_long_idx.value_or(0);
    if (b.frame) b.f[0] = b.f[1] = cur;
    else b.f[par] = cur;

    if (!ref) {
        // C.4.5.3: with no empty frame buffer, bumping while a picture needed
        // for output precedes the current one in output order; C.4.5.2: if
        // the DPB is still full, the current picture is output at once, not
        // stored.
        const auto precedes = [&] {
            for (const Buffer& o : m_buffers)
                for (const Field& f : o.f)
                    if (f.present && f.output && f.poc < p.poc) return true;
            return false;
        };
        while (full() && precedes() && bump(out)) {
        }
        if (full()) {
            out.push_back(p.id);
            if (s.field_pic) {
                m_open_field = kImmediateField;
                m_open_ref = ref;
                m_open_frame_num = s.frame_num;
                m_open_parity = par;
            }
            return;
        }
    }
    // C.4.5.1 / C.4.5.3: bumping until a frame buffer is empty. A
    // non-conforming stream that keeps every buffer for reference is stored
    // over the size rather than dropped.
    while (full() && bump(out)) {
    }
    m_buffers.push_back(b);
    if (s.field_pic) {
        m_open_field = static_cast<i32>(m_buffers.size() - 1);
        m_open_ref = ref;
        m_open_frame_num = s.frame_num;
        m_open_parity = par;
    }
}

void H264Dpb::flush(std::vector<u64>& out) {
    while (bump(out)) {
    }
    clear();
}

void H264Dpb::clear() {
    m_buffers.clear();
    m_max_long_term_frame_idx.reset();
    m_prev_ref_frame_num = 0;
    m_open_field = kNoField;
}

bool H264Dpb::holds(u64 id) const {
    for (const Buffer& b : m_buffers) {
        if (b.non_existing || !b.used()) continue;
        for (const Field& f : b.f)
            if (f.present && f.id == id) return true;
    }
    return false;
}

u32 H264Dpb::fullness() const { return static_cast<u32>(m_buffers.size()); }

std::vector<u64> H264Dpb::held() const {
    std::vector<u64> ids;
    for (const Buffer& b : m_buffers) {
        if (b.non_existing) continue;
        for (const Field& f : b.f)
            if (f.present && std::find(ids.begin(), ids.end(), f.id) == ids.end()) ids.push_back(f.id);
    }
    return ids;
}

}  // namespace vitreo::media::codec
