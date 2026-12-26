// SPDX-License-Identifier: LGPL-2.1-only
//
// Test-only ISO base media file writer (see iso_bmff_writer.hpp).

#include "iso_bmff_writer.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace vitreo::mediatest {

namespace {

[[noreturn]] void fail(const char* what) {
    std::fprintf(stderr, "iso_bmff_writer: %s\n", what);
    std::abort();
}

class Out {
public:
    void u8_(u32 v) { b.push_back(static_cast<u8>(v)); }
    void u16_(u32 v) { u8_(v >> 8); u8_(v); }
    void u24_(u32 v) { u8_(v >> 16); u16_(v); }
    void u32_(u32 v) { u16_(v >> 16); u16_(v); }
    void u64_(u64 v) { u32_(static_cast<u32>(v >> 32)); u32_(static_cast<u32>(v)); }
    void bytes(const std::vector<u8>& v) { b.insert(b.end(), v.begin(), v.end()); }
    void zeros(usize n) { b.insert(b.end(), n, 0); }
    /// Opens a box; returns the offset of its size field.
    usize open(u32 type) {
        const usize at = b.size();
        u32_(0);
        u32_(type);
        return at;
    }
    usize open_full(u32 type, u8 version, u32 flags) {
        const usize at = open(type);
        u8_(version);
        u24_(flags);
        return at;
    }
    void close(usize at) {
        const u64 n = b.size() - at;
        if (n > 0xFFFFFFFFull) fail("box over 4 GiB");
        put32(at, static_cast<u32>(n));
    }
    void put32(usize at, u32 v) {
        b[at] = static_cast<u8>(v >> 24);
        b[at + 1] = static_cast<u8>(v >> 16);
        b[at + 2] = static_cast<u8>(v >> 8);
        b[at + 3] = static_cast<u8>(v);
    }
    void put64(usize at, u64 v) {
        put32(at, static_cast<u32>(v >> 32));
        put32(at + 4, static_cast<u32>(v));
    }
    std::vector<u8> b;
};

void matrix(Out& o, const std::array<i32, 9>& m) {
    for (i32 v : m) o.u32_(static_cast<u32>(v));
}

u32 packed_language(const std::string& l) {
    // ISO-639-2/T, each char - 0x60 in 5 bits (14496-12 8.4.2.3).
    if (l.size() != 3) fail("language");
    return ((static_cast<u32>(l[0]) - 0x60) << 10) | ((static_cast<u32>(l[1]) - 0x60) << 5) |
           (static_cast<u32>(l[2]) - 0x60);
}

i64 track_media_duration(const WTrack& t) {
    i64 d = 0;
    for (const auto& s : t.samples) d += s.duration;
    return d;
}

i64 track_movie_duration(const WTrack& t, u32 movie_ts) {
    if (!t.edits.empty()) {
        i64 d = 0;
        for (const auto& e : t.edits) d += e.segment_duration;
        return d;
    }
    return track_media_duration(t) * movie_ts / t.timescale;
}

struct Chunk {
    usize track;
    usize first, count;
    u64 offset{0};
};

// Interleaves chunks by decode time across tracks.
std::vector<Chunk> plan_chunks(const std::vector<WTrack>& tracks) {
    struct Cursor { usize next{0}; i64 dts{0}; };
    std::vector<Cursor> cur(tracks.size());
    std::vector<Chunk> chunks;
    for (;;) {
        usize best = tracks.size();
        double best_t = 0;
        for (usize i = 0; i < tracks.size(); ++i) {
            if (cur[i].next >= tracks[i].samples.size()) continue;
            const double t = static_cast<double>(cur[i].dts) / tracks[i].timescale;
            if (best == tracks.size() || t < best_t) best = i, best_t = t;
        }
        if (best == tracks.size()) break;
        const WTrack& t = tracks[best];
        Chunk c{best, cur[best].next, 0};
        const u32 entry = t.samples[c.first].entry_index;
        while (c.count < std::max<u32>(1, t.samples_per_chunk) && c.first + c.count < t.samples.size() &&
               t.samples[c.first + c.count].entry_index == entry) {
            cur[best].dts += t.samples[c.first + c.count].duration;
            ++c.count;
        }
        cur[best].next += c.count;
        chunks.push_back(c);
    }
    return chunks;
}

void write_ftyp(Out& o, const WOptions& opt) {
    const usize at = o.open(fourcc("ftyp"));
    o.u32_(opt.major_brand);
    o.u32_(0x200);
    for (u32 c : opt.compatible) o.u32_(c);
    o.close(at);
}

void write_mvhd(Out& o, const std::vector<WTrack>& tracks, const WOptions& opt, bool fragmented) {
    i64 dur = 0;
    if (!fragmented)
        for (const auto& t : tracks) dur = std::max(dur, track_movie_duration(t, opt.mvhd_timescale));
    u32 next_id = 1;
    for (const auto& t : tracks) next_id = std::max(next_id, t.id + 1);
    const usize at = o.open_full(fourcc("mvhd"), 0, 0);
    o.u32_(0);
    o.u32_(0);
    o.u32_(opt.mvhd_timescale);
    o.u32_(static_cast<u32>(dur));
    o.u32_(0x00010000);  // rate 1.0
    o.u16_(0x0100);      // volume 1.0
    o.zeros(10);
    matrix(o, opt.mvhd_matrix);
    o.zeros(24);  // pre_defined
    o.u32_(next_id);
    o.close(at);
}

void write_stbl(Out& o, const WTrack& t, const WOptions& opt, std::vector<usize>& chunk_offset_fields,
                const std::vector<Chunk>& chunks, usize track_index, bool fragmented) {
    const usize stbl = o.open(fourcc("stbl"));
    {
        const usize at = o.open_full(fourcc("stsd"), 0, 0);
        o.u32_(static_cast<u32>(t.sample_entries.size()));
        for (const auto& e : t.sample_entries) o.bytes(e);
        o.close(at);
    }
    const std::vector<WSample> none;
    const auto& samples = fragmented ? none : t.samples;
    {
        // stts: run-length of durations
        std::vector<std::pair<u32, u32>> runs;
        for (const auto& s : samples) {
            if (!runs.empty() && runs.back().second == s.duration) ++runs.back().first;
            else runs.push_back({1, s.duration});
        }
        const usize at = o.open_full(fourcc("stts"), 0, 0);
        o.u32_(static_cast<u32>(runs.size()));
        for (auto [n, d] : runs) o.u32_(n), o.u32_(d);
        o.close(at);
    }
    const bool any_cts = std::any_of(samples.begin(), samples.end(), [](const WSample& s) { return s.cts_offset != 0; });
    if (any_cts) {
        const bool negative =
            std::any_of(samples.begin(), samples.end(), [](const WSample& s) { return s.cts_offset < 0; });
        std::vector<std::pair<u32, i32>> runs;
        for (const auto& s : samples) {
            if (!runs.empty() && runs.back().second == s.cts_offset) ++runs.back().first;
            else runs.push_back({1, s.cts_offset});
        }
        const usize at = o.open_full(fourcc("ctts"), negative ? 1 : 0, 0);
        o.u32_(static_cast<u32>(runs.size()));
        for (auto [n, d] : runs) o.u32_(n), o.u32_(static_cast<u32>(d));
        o.close(at);
    }
    const bool all_sync = std::all_of(samples.begin(), samples.end(), [](const WSample& s) { return s.sync; });
    if (!all_sync) {
        const usize at = o.open_full(fourcc("stss"), 0, 0);
        u32 n = 0;
        for (const auto& s : samples) n += s.sync ? 1 : 0;
        o.u32_(n);
        for (usize i = 0; i < samples.size(); ++i)
            if (samples[i].sync) o.u32_(static_cast<u32>(i + 1));
        o.close(at);
    }
    std::vector<const Chunk*> mine;
    if (!fragmented)
        for (const auto& c : chunks)
            if (c.track == track_index) mine.push_back(&c);
    {
        // stsc: first_chunk, samples_per_chunk, sample_description_index
        struct Run { u32 first, n, entry; };
        std::vector<Run> runs;
        for (usize i = 0; i < mine.size(); ++i) {
            const u32 n = static_cast<u32>(mine[i]->count);
            const u32 e = samples[mine[i]->first].entry_index;
            if (!runs.empty() && runs.back().n == n && runs.back().entry == e) continue;
            runs.push_back({static_cast<u32>(i + 1), n, e});
        }
        const usize at = o.open_full(fourcc("stsc"), 0, 0);
        o.u32_(static_cast<u32>(runs.size()));
        for (const auto& r : runs) o.u32_(r.first), o.u32_(r.n), o.u32_(r.entry);
        o.close(at);
    }
    if (opt.stz2 && !fragmented) {
        const usize at = o.open_full(fourcc("stz2"), 0, 0);
        o.u24_(0);
        o.u8_(16);
        o.u32_(static_cast<u32>(samples.size()));
        for (const auto& s : samples) {
            if (s.data.size() > 0xFFFF) fail("stz2 sample over 16 bits");
            o.u16_(static_cast<u32>(s.data.size()));
        }
        o.close(at);
    } else {
        const bool constant = !samples.empty() && std::all_of(samples.begin(), samples.end(), [&](const WSample& s) {
            return s.data.size() == samples[0].data.size();
        }) && t.samples_per_chunk > 1;
        const usize at = o.open_full(fourcc("stsz"), 0, 0);
        o.u32_(constant ? static_cast<u32>(samples[0].data.size()) : 0u);
        o.u32_(static_cast<u32>(samples.size()));
        if (!constant)
            for (const auto& s : samples) o.u32_(static_cast<u32>(s.data.size()));
        o.close(at);
    }
    {
        const usize at = o.open_full(fourcc(opt.co64 ? "co64" : "stco"), 0, 0);
        o.u32_(static_cast<u32>(mine.size()));
        for (usize i = 0; i < mine.size(); ++i) {
            chunk_offset_fields.push_back(o.b.size());
            if (opt.co64) o.u64_(0);
            else o.u32_(0);
        }
        o.close(at);
    }
    o.close(stbl);
}

void write_trak(Out& o, const WTrack& t, const WOptions& opt, std::vector<usize>& chunk_offset_fields,
                const std::vector<Chunk>& chunks, usize index, bool fragmented) {
    const usize trak = o.open(fourcc("trak"));
    {
        const usize at = o.open_full(fourcc("tkhd"), 0, 7);
        o.u32_(0);
        o.u32_(0);
        o.u32_(t.id);
        o.u32_(0);
        o.u32_(fragmented ? 0u : static_cast<u32>(track_movie_duration(t, opt.mvhd_timescale)));
        o.zeros(8);
        o.u16_(0);                                          // layer
        o.u16_(t.handler == fourcc("soun") ? 1 : 0);        // alternate_group
        o.u16_(t.handler == fourcc("soun") ? 0x0100 : 0);  // volume
        o.u16_(0);
        matrix(o, t.matrix);
        o.u32_(u32{t.width} << 16);
        o.u32_(u32{t.height} << 16);
        o.close(at);
    }
    if (!t.edits.empty()) {
        const usize edts = o.open(fourcc("edts"));
        const bool v1 = std::any_of(t.edits.begin(), t.edits.end(), [](const WEdit& e) {
            return e.segment_duration > 0xFFFFFFFFll || e.media_time > 0x7FFFFFFFll;
        });
        const usize at = o.open_full(fourcc("elst"), v1 ? 1 : 0, 0);
        o.u32_(static_cast<u32>(t.edits.size()));
        for (const auto& e : t.edits) {
            if (v1) o.u64_(static_cast<u64>(e.segment_duration)), o.u64_(static_cast<u64>(e.media_time));
            else o.u32_(static_cast<u32>(e.segment_duration)), o.u32_(static_cast<u32>(e.media_time));
            o.u32_(static_cast<u32>(e.rate));
        }
        o.close(at);
        o.close(edts);
    }
    const usize mdia = o.open(fourcc("mdia"));
    {
        const usize at = o.open_full(fourcc("mdhd"), 0, 0);
        o.u32_(0);
        o.u32_(0);
        o.u32_(t.timescale);
        o.u32_(fragmented ? 0u : static_cast<u32>(track_media_duration(t)));
        o.u16_(packed_language(t.language));
        o.u16_(0);
        o.close(at);
    }
    {
        const usize at = o.open_full(fourcc("hdlr"), 0, 0);
        o.u32_(0);
        o.u32_(t.handler);
        o.zeros(12);
        const char* name = t.handler == fourcc("vide") ? "VideoHandler" : t.handler == fourcc("soun") ? "SoundHandler"
                                                                                                        : "TextHandler";
        for (const char* p = name; *p; ++p) o.u8_(static_cast<u8>(*p));
        o.u8_(0);
        o.close(at);
    }
    const usize minf = o.open(fourcc("minf"));
    if (t.handler == fourcc("vide")) {
        const usize at = o.open_full(fourcc("vmhd"), 0, 1);
        o.zeros(8);
        o.close(at);
    } else if (t.handler == fourcc("soun")) {
        const usize at = o.open_full(fourcc("smhd"), 0, 0);
        o.zeros(4);
        o.close(at);
    } else {
        o.close(o.open_full(fourcc("nmhd"), 0, 0));
    }
    {
        const usize dinf = o.open(fourcc("dinf"));
        const usize dref = o.open_full(fourcc("dref"), 0, 0);
        o.u32_(1);
        o.close(o.open_full(fourcc("url "), 0, 1));  // self-contained
        o.close(dref);
        o.close(dinf);
    }
    write_stbl(o, t, opt, chunk_offset_fields, chunks, index, fragmented);
    o.close(minf);
    o.close(mdia);
    o.close(trak);
}

u32 sample_flags(const WSample& s) {
    // 14496-12 8.8.3.1: sample_depends_on (2 = does not depend: I picture),
    // sample_is_non_sync_sample bit 16.
    return s.sync ? 0x02000000u : 0x01010000u;
}

void write_moov(Out& o, const std::vector<WTrack>& tracks, const WOptions& opt, std::vector<usize>& fields,
                const std::vector<Chunk>& chunks) {
    const usize moov = o.open(fourcc("moov"));
    write_mvhd(o, tracks, opt, opt.fragmented);
    for (usize i = 0; i < tracks.size(); ++i) write_trak(o, tracks[i], opt, fields, chunks, i, opt.fragmented);
    if (opt.fragmented) {
        const usize mvex = o.open(fourcc("mvex"));
        {
            i64 dur = 0;
            for (const auto& t : tracks) dur = std::max(dur, track_movie_duration(t, opt.mvhd_timescale));
            const usize at = o.open_full(fourcc("mehd"), 0, 0);
            o.u32_(static_cast<u32>(dur));
            o.close(at);
        }
        for (const auto& t : tracks) {
            const usize at = o.open_full(fourcc("trex"), 0, 0);
            o.u32_(t.id);
            o.u32_(1);  // default_sample_description_index
            o.u32_(0);
            o.u32_(0);
            o.u32_(0);
            o.close(at);
        }
        o.close(mvex);
    }
    o.close(moov);
}

void write_fragments(Out& o, const std::vector<WTrack>& tracks, const WOptions& opt, WLayout& lay) {
    // Cut times: every samples_per_fragment samples of the first track.
    const WTrack& lead = tracks[0];
    std::vector<double> cuts;  // seconds
    {
        i64 dts = 0;
        for (usize i = 0; i < lead.samples.size(); ++i) {
            if (i > 0 && i % opt.samples_per_fragment == 0) cuts.push_back(static_cast<double>(dts) / lead.timescale);
            dts += lead.samples[i].duration;
        }
        cuts.push_back(1e18);
    }
    std::vector<usize> next(tracks.size(), 0);
    std::vector<i64> base(tracks.size(), 0);
    struct Ref { u64 size; u32 duration; };
    std::vector<Ref> refs;
    std::vector<u8> body;  // moof+mdat pairs, appended after the sidx
    Out f;
    u32 seq = 1;
    for (double cut : cuts) {
        // Samples of each track with dts < cut.
        std::vector<std::pair<usize, usize>> ranges(tracks.size());
        std::vector<i64> end_dts = base;
        for (usize t = 0; t < tracks.size(); ++t) {
            usize i = next[t];
            i64 d = base[t];
            while (i < tracks[t].samples.size() && static_cast<double>(d) / tracks[t].timescale < cut) {
                d += tracks[t].samples[i].duration;
                ++i;
            }
            ranges[t] = {next[t], i};
            end_dts[t] = d;
        }
        bool any = false;
        for (auto [a, b] : ranges) any |= b > a;
        if (!any) break;
        const usize moof_at = f.b.size();
        const usize moof = f.open(fourcc("moof"));
        {
            const usize at = f.open_full(fourcc("mfhd"), 0, 0);
            f.u32_(seq++);
            f.close(at);
        }
        std::vector<usize> data_offset_fields(tracks.size(), 0);
        for (usize t = 0; t < tracks.size(); ++t) {
            auto [a, b] = ranges[t];
            if (b == a) continue;
            const usize traf = f.open(fourcc("traf"));
            {
                const usize at = f.open_full(fourcc("tfhd"), 0, 0x020000);  // default-base-is-moof
                f.u32_(tracks[t].id);
                f.close(at);
            }
            {
                const usize at = f.open_full(fourcc("tfdt"), 1, 0);
                f.u64_(static_cast<u64>(base[t]));
                f.close(at);
            }
            const bool cts = std::any_of(tracks[t].samples.begin() + static_cast<long>(a),
                                         tracks[t].samples.begin() + static_cast<long>(b),
                                         [](const WSample& s) { return s.cts_offset != 0; });
            const u32 flags = 0x000001 | 0x000100 | 0x000200 | 0x000400 | (cts ? 0x000800u : 0u);
            const usize at = f.open_full(fourcc("trun"), 1, flags);
            f.u32_(static_cast<u32>(b - a));
            data_offset_fields[t] = f.b.size();
            f.u32_(0);
            for (usize i = a; i < b; ++i) {
                const WSample& s = tracks[t].samples[i];
                f.u32_(s.duration);
                f.u32_(static_cast<u32>(s.data.size()));
                f.u32_(sample_flags(s));
                if (cts) f.u32_(static_cast<u32>(s.cts_offset));
            }
            f.close(at);
            f.close(traf);
        }
        f.close(moof);
        const usize mdat = f.open(fourcc("mdat"));
        for (usize t = 0; t < tracks.size(); ++t) {
            auto [a, b] = ranges[t];
            if (b == a) continue;
            f.put32(data_offset_fields[t], static_cast<u32>(f.b.size() - moof_at));
            for (usize i = a; i < b; ++i) f.bytes(tracks[t].samples[i].data);
        }
        f.close(mdat);
        refs.push_back({f.b.size() - moof_at, static_cast<u32>(end_dts[0] - base[0])});
        for (usize t = 0; t < tracks.size(); ++t) next[t] = ranges[t].second, base[t] = end_dts[t];
        ++lay.fragments;
    }
    if (opt.sidx) {
        const usize at = o.open_full(fourcc("sidx"), 1, 0);
        o.u32_(lead.id);
        o.u32_(lead.timescale);
        o.u64_(0);  // earliest_presentation_time
        o.u64_(0);  // first_offset: the first moof follows the sidx
        o.u16_(0);
        o.u16_(static_cast<u32>(refs.size()));
        for (const auto& r : refs) {
            o.u32_(static_cast<u32>(r.size));  // reference_type 0 (media)
            o.u32_(r.duration);
            o.u32_(0x90000000u);  // starts_with_SAP 1, SAP_type 1
        }
        o.close(at);
    }
    lay.mdat_offset = o.b.size() + 8;  // first moof; its mdat follows
    o.b.insert(o.b.end(), f.b.begin(), f.b.end());
}

}  // namespace

std::vector<u8> write_isobmff(const std::vector<WTrack>& tracks, const WOptions& opt, WLayout* layout) {
    if (tracks.empty()) fail("no tracks");
    WLayout lay;
    Out o;
    write_ftyp(o, opt);
    if (opt.fragmented) {
        std::vector<usize> unused;
        lay.moov_offset = o.b.size();
        write_moov(o, tracks, opt, unused, {});
        write_fragments(o, tracks, opt, lay);
        if (layout) *layout = lay;
        return std::move(o.b);
    }
    const auto chunks = plan_chunks(tracks);
    std::vector<usize> fields;
    auto write_mdat = [&] {
        const usize at = o.open(fourcc("mdat"));
        lay.mdat_offset = at;
        std::vector<u64> offsets;
        for (const auto& c : chunks) {
            offsets.push_back(o.b.size());
            for (usize i = c.first; i < c.first + c.count; ++i) o.bytes(tracks[c.track].samples[i].data);
        }
        o.close(at);
        return offsets;
    };
    std::vector<u64> offsets;
    if (opt.moov_last) {
        offsets = write_mdat();
        lay.moov_offset = o.b.size();
        write_moov(o, tracks, opt, fields, chunks);
    } else {
        lay.moov_offset = o.b.size();
        write_moov(o, tracks, opt, fields, chunks);
        offsets = write_mdat();
    }
    // fields are in track order, chunks of a track in file order; map them.
    usize k = 0;
    for (usize t = 0; t < tracks.size(); ++t) {
        for (usize c = 0; c < chunks.size(); ++c) {
            if (chunks[c].track != t) continue;
            if (opt.co64) o.put64(fields[k], offsets[c]);
            else {
                if (offsets[c] > 0xFFFFFFFFull) fail("stco offset over 32 bits");
                o.put32(fields[k], static_cast<u32>(offsets[c]));
            }
            ++k;
        }
    }
    if (layout) *layout = lay;
    return std::move(o.b);
}

// ------------------------------------------------------------------ NAL helpers

std::vector<std::vector<u8>> annexb_nals(const EsStream& es, const AccessUnit& au) {
    std::vector<std::vector<u8>> out;
    const u8* p = es.bytes.data() + au.offset;
    const usize n = au.size;
    usize i = 0, start = SIZE_MAX;
    while (i + 3 <= n) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            if (start != SIZE_MAX) {
                usize end = i;
                while (end > start && p[end - 1] == 0) --end;
                out.emplace_back(p + start, p + end);
            }
            i += 3;
            start = i;
            continue;
        }
        ++i;
    }
    if (start != SIZE_MAX && start < n) out.emplace_back(p + start, p + n);
    return out;
}

namespace {

bool is_parameter_set(const std::vector<u8>& nal, bool hevc) {
    if (nal.empty()) return false;
    if (hevc) {
        const int t = (nal[0] >> 1) & 0x3F;
        return t == 32 || t == 33 || t == 34;
    }
    const int t = nal[0] & 0x1F;
    return t == 7 || t == 8;
}

}  // namespace

std::vector<u8> length_prefixed(const EsStream& es, const AccessUnit& au, bool hevc, bool keep_parameter_sets) {
    std::vector<u8> out;
    for (const auto& nal : annexb_nals(es, au)) {
        if (!keep_parameter_sets && is_parameter_set(nal, hevc)) continue;
        const u32 len = static_cast<u32>(nal.size());
        out.push_back(static_cast<u8>(len >> 24));
        out.push_back(static_cast<u8>(len >> 16));
        out.push_back(static_cast<u8>(len >> 8));
        out.push_back(static_cast<u8>(len));
        out.insert(out.end(), nal.begin(), nal.end());
    }
    return out;
}

std::vector<std::vector<u8>> first_parameter_sets(const EsStream& es, bool hevc) {
    for (const auto& au : es.aus) {
        if (!au.key) continue;
        std::vector<std::vector<u8>> vps, sps, pps;
        for (const auto& nal : annexb_nals(es, au)) {
            if (nal.empty()) continue;
            if (hevc) {
                const int t = (nal[0] >> 1) & 0x3F;
                if (t == 32) vps.push_back(nal);
                if (t == 33) sps.push_back(nal);
                if (t == 34) pps.push_back(nal);
            } else {
                const int t = nal[0] & 0x1F;
                if (t == 7) sps.push_back(nal);
                if (t == 8) pps.push_back(nal);
            }
        }
        std::vector<std::vector<u8>> out;
        if (hevc) {
            if (vps.empty()) fail("no VPS");
            out.push_back(vps[0]);
        }
        if (sps.empty() || pps.empty()) fail("no SPS/PPS");
        out.push_back(sps[0]);
        out.push_back(pps[0]);
        return out;
    }
    fail("no key frame");
}

namespace {

// RBSP of a NAL unit payload (emulation_prevention_three_byte removed).
std::vector<u8> rbsp_of(const std::vector<u8>& nal, usize from) {
    std::vector<u8> r;
    int zeros = 0;
    for (usize i = from; i < nal.size(); ++i) {
        if (zeros >= 2 && nal[i] == 3) {
            zeros = 0;
            continue;
        }
        zeros = nal[i] == 0 ? zeros + 1 : 0;
        r.push_back(nal[i]);
    }
    return r;
}

void put_descr(std::vector<u8>& out, u8 tag, const std::vector<u8>& body) {
    out.push_back(tag);
    // 14496-1 8.3.3 sizeOfInstance: 7 bits per byte, 0x80 = more.
    const usize n = body.size();
    if (n >= (1u << 21)) fail("descriptor too long");
    if (n >= (1u << 14)) out.push_back(static_cast<u8>(0x80 | (n >> 14)));
    if (n >= (1u << 7)) out.push_back(static_cast<u8>(0x80 | ((n >> 7) & 0x7F)));
    out.push_back(static_cast<u8>(n & 0x7F));
    out.insert(out.end(), body.begin(), body.end());
}

void visual_entry_head(Out& o, u16 w, u16 h) {
    o.zeros(6);
    o.u16_(1);  // data_reference_index
    o.u16_(0);
    o.u16_(0);
    o.zeros(12);
    o.u16_(w);
    o.u16_(h);
    o.u32_(0x00480000);
    o.u32_(0x00480000);
    o.u32_(0);
    o.u16_(1);  // frame_count
    o.zeros(32);  // compressorname
    o.u16_(0x0018);
    o.u16_(0xFFFF);  // pre_defined = -1
}

}  // namespace

std::vector<u8> avcc_payload(const EsStream& es) {
    const auto ps = first_parameter_sets(es, false);
    const auto& sps = ps[0];
    const auto& pps = ps[1];
    if (sps.size() < 4) fail("short SPS");
    Out o;
    o.u8_(1);
    o.u8_(sps[1]);
    o.u8_(sps[2]);
    o.u8_(sps[3]);
    o.u8_(0xFC | 3);  // lengthSizeMinusOne = 3
    o.u8_(0xE0 | 1);
    o.u16_(static_cast<u32>(sps.size()));
    o.bytes(sps);
    o.u8_(1);
    o.u16_(static_cast<u32>(pps.size()));
    o.bytes(pps);
    if (sps[1] == 100 || sps[1] == 110 || sps[1] == 122 || sps[1] == 144) {
        // The test streams are 4:2:0 8-bit (mf_test_media.hpp).
        o.u8_(0xFC | 1);
        o.u8_(0xF8 | 0);
        o.u8_(0xF8 | 0);
        o.u8_(0);
    }
    return std::move(o.b);
}

std::vector<u8> hvcc_payload(const EsStream& es) {
    const auto ps = first_parameter_sets(es, true);
    // profile_tier_level: SPS RBSP after the 2-byte NAL header and the
    // first byte (vps id, max_sub_layers_minus1, temporal_id_nesting).
    const auto r = rbsp_of(ps[1], 2);
    if (r.size() < 13) fail("short HEVC SPS");
    const u8 max_sub_layers_minus1 = (r[0] >> 1) & 7;
    const bool nesting = r[0] & 1;
    const bool main10 = (r[1] & 0x1F) == 2;
    Out o;
    o.u8_(1);
    o.u8_(r[1]);  // profile_space, tier, profile_idc
    for (int i = 2; i < 6; ++i) o.u8_(r[static_cast<usize>(i)]);   // compatibility flags
    for (int i = 6; i < 12; ++i) o.u8_(r[static_cast<usize>(i)]);  // constraint flags
    o.u8_(r[12]);                                                   // level_idc
    o.u16_(0xF000);
    o.u8_(0xFC);
    o.u8_(0xFC | 1);
    o.u8_(0xF8 | (main10 ? 2 : 0));
    o.u8_(0xF8 | (main10 ? 2 : 0));
    o.u16_(0);
    o.u8_(static_cast<u32>(((max_sub_layers_minus1 + 1) << 3) | (nesting ? 4 : 0) | 3));
    o.u8_(3);
    const u8 types[3] = {32, 33, 34};
    for (int i = 0; i < 3; ++i) {
        o.u8_(0x80 | types[i]);  // array_completeness
        o.u16_(1);
        o.u16_(static_cast<u32>(ps[static_cast<usize>(i)].size()));
        o.bytes(ps[static_cast<usize>(i)]);
    }
    return std::move(o.b);
}

std::vector<u8> es_descriptor(u8 object_type, const std::vector<u8>& dsi, u32 avg_bitrate) {
    std::vector<u8> dcd;
    dcd.push_back(object_type);
    dcd.push_back(0x15);  // streamType 5 (audio) << 2 | upStream 0 | reserved 1
    dcd.insert(dcd.end(), {0, 0x18, 0});  // bufferSizeDB 6144
    for (int s = 24; s >= 0; s -= 8) dcd.push_back(static_cast<u8>(avg_bitrate >> s));  // maxBitrate
    for (int s = 24; s >= 0; s -= 8) dcd.push_back(static_cast<u8>(avg_bitrate >> s));  // avgBitrate
    if (!dsi.empty()) put_descr(dcd, 0x05, dsi);
    std::vector<u8> es{0, 1, 0};  // ES_ID 1, no flags
    put_descr(es, 0x04, dcd);
    put_descr(es, 0x06, {2});  // SLConfigDescriptor predefined = 2 (MP4)
    std::vector<u8> out;
    put_descr(out, 0x03, es);
    return out;
}

std::vector<u8> avc_entry(const EsStream& es, u16 w, u16 h, u32 code) {
    Out o;
    const usize at = o.open(code);
    visual_entry_head(o, w, h);
    const usize c = o.open(fourcc("avcC"));
    o.bytes(avcc_payload(es));
    o.close(c);
    o.close(at);
    return std::move(o.b);
}

std::vector<u8> hevc_entry(const EsStream& es, u16 w, u16 h, u32 code) {
    Out o;
    const usize at = o.open(code);
    visual_entry_head(o, w, h);
    const usize c = o.open(fourcc("hvcC"));
    o.bytes(hvcc_payload(es));
    o.close(c);
    o.close(at);
    return std::move(o.b);
}

std::vector<u8> plain_visual_entry(u32 code, u16 w, u16 h) {
    Out o;
    const usize at = o.open(code);
    visual_entry_head(o, w, h);
    o.close(at);
    return std::move(o.b);
}

std::vector<u8> mp4a_entry(u8 object_type, const std::vector<u8>& dsi, u16 channels, u32 rate) {
    Out o;
    const usize at = o.open(fourcc("mp4a"));
    o.zeros(6);
    o.u16_(1);
    o.zeros(8);
    o.u16_(channels);
    o.u16_(16);
    o.u16_(0);
    o.u16_(0);
    o.u32_(rate << 16);
    const usize e = o.open_full(fourcc("esds"), 0, 0);
    o.bytes(es_descriptor(object_type, dsi, 128000));
    o.close(e);
    o.close(at);
    return std::move(o.b);
}

std::vector<u8> pcm_entry(u32 code, u16 channels, u16 bits, u32 rate) {
    Out o;
    const usize at = o.open(code);
    o.zeros(6);
    o.u16_(1);
    o.u16_(0);  // version 0
    o.u16_(0);  // revision
    o.u32_(0);  // vendor
    o.u16_(channels);
    o.u16_(bits);
    o.u16_(0);  // compression id
    o.u16_(0);  // packet size
    o.u32_(rate << 16);
    o.close(at);
    return std::move(o.b);
}

std::vector<u8> tx3g_entry() {
    Out o;
    const usize at = o.open(fourcc("tx3g"));
    o.zeros(6);
    o.u16_(1);
    o.u32_(0);    // displayFlags
    o.u8_(1);     // horizontal-justification: centre
    o.u8_(0xFF);  // vertical-justification: bottom (-1)
    o.u32_(0);    // background-color-rgba
    o.zeros(8);   // BoxRecord
    // StyleRecord: startChar, endChar, font-ID, face-style-flags, font-size, text-color-rgba
    o.u16_(0);
    o.u16_(0);
    o.u16_(1);
    o.u8_(0);
    o.u8_(18);
    o.u32_(0xFFFFFFFFu);
    const usize ftab = o.open(fourcc("ftab"));
    o.u16_(1);
    o.u16_(1);
    o.u8_(5);
    for (const char* p = "Serif"; *p; ++p) o.u8_(static_cast<u8>(*p));
    o.close(ftab);
    o.close(at);
    return std::move(o.b);
}

u32 video_reorder_delay(const EsStream& es) {
    i64 delay = 0;
    for (usize i = 0; i < es.aus.size(); ++i) {
        const i64 display = (es.aus[i].pts + 166666) / 333333;
        delay = std::max(delay, static_cast<i64>(i) - display);
    }
    return static_cast<u32>(delay);
}

WTrack video_track(const EsStream& es, u32 id, bool hevc, u32 code, u16 w, u16 h) {
    WTrack t;
    t.id = id;
    t.handler = fourcc("vide");
    t.timescale = 30000;
    t.width = w;
    t.height = h;
    const bool in_band = code == fourcc("avc3") || code == fourcc("hev1");
    t.sample_entries.push_back(hevc ? hevc_entry(es, w, h, code) : avc_entry(es, w, h, code));
    const i64 delay = video_reorder_delay(es);
    for (usize i = 0; i < es.aus.size(); ++i) {
        const auto& au = es.aus[i];
        WSample s;
        s.data = length_prefixed(es, au, hevc, in_band);
        s.duration = 1000;
        const i64 display = (au.pts + 166666) / 333333;
        s.cts_offset = static_cast<i32>((display + delay - static_cast<i64>(i)) * 1000);
        s.sync = au.key;
        t.samples.push_back(std::move(s));
    }
    return t;
}

WTrack aac_track(const EsStream& es, u32 id, u32 rate, u16 channels) {
    WTrack t;
    t.id = id;
    t.handler = fourcc("soun");
    t.timescale = rate;
    t.sample_entries.push_back(mp4a_entry(0x40, es.config, channels, rate));
    for (const auto& au : es.aus) {
        WSample s;
        s.data.assign(es.bytes.begin() + static_cast<long>(au.offset),
                      es.bytes.begin() + static_cast<long>(au.offset + au.size));
        s.duration = 1024;
        t.samples.push_back(std::move(s));
    }
    return t;
}

}  // namespace vitreo::mediatest
