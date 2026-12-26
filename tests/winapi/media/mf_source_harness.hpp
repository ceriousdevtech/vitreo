// SPDX-License-Identifier: LGPL-2.1-only
// Test harness for the media sources. Opens a Vitreo source over a file byte
// stream (MFCreateFile semantics through HostMfFileIo) and prints what
// tools/oracle_probe/mf_m5_source_probe.c prints, in its notation, so the "==
// Source <file>" / "== Source state machine" / "== Source requests" rows can
// be compared line by line.
#pragma once

#include "fake_byte_stream.hpp"
#include "host_mf_file_io.hpp"
#include "media/mf_test_containers.hpp"
#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_descriptors.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfsrc/mf_media_source.hpp"

#include <cstdarg>
#include <cstring>
#include <filesystem>
#include <map>

namespace vitreo::winapi::mftest {

inline std::string sfmt(const char* f, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

/// The names mf_probe_common.h's table gives the GUIDs these rows use; any
/// other key prints braced, any other value "unnamed" or "base-tag-N".
inline std::string source_guid_name(const MfGuid& g, bool value) {
    using namespace mfguid;
    namespace s = mfsrc;
    static const std::vector<std::pair<MfGuid, const char*>> names = {
        {MF_MT_MAJOR_TYPE, "MF_MT_MAJOR_TYPE"}, {MF_MT_SUBTYPE, "MF_MT_SUBTYPE"},
        {MF_MT_ALL_SAMPLES_INDEPENDENT, "MF_MT_ALL_SAMPLES_INDEPENDENT"},
        {MF_MT_FIXED_SIZE_SAMPLES, "MF_MT_FIXED_SIZE_SAMPLES"}, {MF_MT_SAMPLE_SIZE, "MF_MT_SAMPLE_SIZE"},
        {MF_MT_AM_FORMAT_TYPE, "MF_MT_AM_FORMAT_TYPE"}, {MF_MT_USER_DATA, "MF_MT_USER_DATA"},
        {MF_MT_AUDIO_NUM_CHANNELS, "MF_MT_AUDIO_NUM_CHANNELS"},
        {MF_MT_AUDIO_SAMPLES_PER_SECOND, "MF_MT_AUDIO_SAMPLES_PER_SECOND"},
        {MF_MT_AUDIO_AVG_BYTES_PER_SECOND, "MF_MT_AUDIO_AVG_BYTES_PER_SECOND"},
        {MF_MT_AUDIO_BLOCK_ALIGNMENT, "MF_MT_AUDIO_BLOCK_ALIGNMENT"},
        {MF_MT_AUDIO_BITS_PER_SAMPLE, "MF_MT_AUDIO_BITS_PER_SAMPLE"},
        {MF_MT_AUDIO_CHANNEL_MASK, "MF_MT_AUDIO_CHANNEL_MASK"},
        {MF_MT_AUDIO_PREFER_WAVEFORMATEX, "MF_MT_AUDIO_PREFER_WAVEFORMATEX"},
        {MF_MT_AAC_PAYLOAD_TYPE, "MF_MT_AAC_PAYLOAD_TYPE"},
        {MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, "MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION"},
        {MF_MT_FRAME_SIZE, "MF_MT_FRAME_SIZE"}, {MF_MT_FRAME_RATE, "MF_MT_FRAME_RATE"},
        {MF_MT_PIXEL_ASPECT_RATIO, "MF_MT_PIXEL_ASPECT_RATIO"}, {MF_MT_INTERLACE_MODE, "MF_MT_INTERLACE_MODE"},
        {MF_MT_VIDEO_NOMINAL_RANGE, "MF_MT_VIDEO_NOMINAL_RANGE"},
        {MF_MT_MINIMUM_DISPLAY_APERTURE, "MF_MT_MINIMUM_DISPLAY_APERTURE"},
        {MF_MT_AVG_BITRATE, "MF_MT_AVG_BITRATE"}, {MF_MT_MPEG2_PROFILE, "MF_MT_MPEG2_PROFILE"},
        {MF_MT_MPEG2_LEVEL, "MF_MT_MPEG2_LEVEL"}, {MF_MT_MPEG_SEQUENCE_HEADER, "MF_MT_MPEG_SEQUENCE_HEADER"},
        {s::MF_MT_MPEG4_SAMPLE_DESCRIPTION, "MF_MT_MPEG4_SAMPLE_DESCRIPTION"},
        {s::MF_MT_MPEG4_CURRENT_SAMPLE_ENTRY, "MF_MT_MPEG4_CURRENT_SAMPLE_ENTRY"},
        {s::MF_MT_VIDEO_ROTATION, "MF_MT_VIDEO_ROTATION"}, {s::MF_NALU_LENGTH_SET, "MF_NALU_LENGTH_SET"},
        {s::MF_PD_DURATION, "MF_PD_DURATION"}, {s::MF_PD_MIME_TYPE, "MF_PD_MIME_TYPE"},
        {s::MF_PD_TOTAL_FILE_SIZE, "MF_PD_TOTAL_FILE_SIZE"}, {s::MF_PD_LAST_MODIFIED_TIME, "MF_PD_LAST_MODIFIED_TIME"},
        {s::MF_PD_AUDIO_ENCODING_BITRATE, "MF_PD_AUDIO_ENCODING_BITRATE"},
        {s::MF_PD_AUDIO_ISVARIABLEBITRATE, "MF_PD_AUDIO_ISVARIABLEBITRATE"},
        {s::MF_SD_AUDIO_ENCODER_DELAY, "MF_SD_AUDIO_ENCODER_DELAY"},
        {s::MF_SD_AUDIO_ENCODER_PADDING, "MF_SD_AUDIO_ENCODER_PADDING"},
        {MFMediaType_Audio, "MFMediaType_Audio"}, {MFMediaType_Video, "MFMediaType_Video"},
        {MFAudioFormat_AAC, "MFAudioFormat_AAC"}, {MFAudioFormat_PCM, "MFAudioFormat_PCM"},
        {MFAudioFormat_Float, "MFAudioFormat_Float"}, {mft::MFAudioFormat_MP3, "MFAudioFormat_MP3"},
        {mft::MFVideoFormat_H264, "MFVideoFormat_H264"}, {mft::MFVideoFormat_HEVC, "MFVideoFormat_HEVC"},
    };
    for (const auto& [k, n] : names)
        if (k == g) return n;
    if (value) {
        const MfGuid base = mf_guid(0, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
        MfGuid t = g;
        t.data1 = 0;
        if (t == base && g.data1 < 0x10000) return sfmt("base-tag-%u", g.data1);
        return "unnamed";
    }
    return sfmt("{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", g.data1, g.data2, g.data3, g.data4[0],
                g.data4[1], g.data4[2], g.data4[3], g.data4[4], g.data4[5], g.data4[6], g.data4[7]);
}

/// The probe's blob_class: in-file, tail12+in-file, annexb-of-file, other.
inline std::string blob_class(const std::vector<u8>& file, const std::vector<u8>& p) {
    auto in_file = [&](const u8* d, usize n) {
        if (!n || n > file.size()) return false;
        return std::search(file.begin(), file.end(), d, d + n) != file.end();
    };
    if (p.empty()) return "empty";
    if (in_file(p.data(), p.size())) return "in-file";
    if (p.size() > 12 && in_file(p.data() + 12, p.size() - 12)) return "tail12+in-file";
    if (p.size() >= 4 && p[0] == 0 && p[1] == 0 && (p[2] == 1 || (p[2] == 0 && p[3] == 1))) {
        usize i = 0, start = SIZE_MAX;
        bool ok = true;
        while (i + 3 <= p.size()) {
            if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
                if (start != SIZE_MAX) {
                    usize end = i;
                    while (end > start && p[end - 1] == 0) --end;
                    ok = ok && in_file(p.data() + start, end - start);
                }
                i += 3;
                start = i;
                continue;
            }
            ++i;
        }
        if (start != SIZE_MAX && start < p.size()) ok = ok && in_file(p.data() + start, p.size() - start);
        return ok ? "annexb-of-file" : "annexb-other";
    }
    return "other";
}

/// "<prefix> count -> 00000000 N" and one line per attribute, as m5_attrs.
inline void attr_rows(std::vector<std::string>& out, const std::string& prefix, const std::vector<MfAttributeStore::Item>& items,
                      const std::vector<u8>& file) {
    out.push_back(sfmt("%s count -> 00000000 %zu", prefix.c_str(), items.size()));
    for (const auto& it : items) {
        std::string vt, val;
        switch (it.vt) {
            case 19: vt = "VT_UI4"; val = sfmt("u32=%u", it.u32v); break;
            case 21: vt = "VT_UI8"; val = sfmt("u64=%u,%u", static_cast<u32>(it.u64v >> 32), static_cast<u32>(it.u64v)); break;
            case 72: vt = "VT_CLSID"; val = "guid=" + source_guid_name(it.guid, true); break;
            case 31: {
                vt = "VT_LPWSTR";
                std::string s;
                for (char16_t c : it.str) s.push_back(static_cast<char>(c < 0x80 ? c : '?'));
                val = "str=" + s;
                break;
            }
            case 0x1011:
                vt = "VT_VECTOR | VT_UI1";
                val = it.key == mfsrc::MF_PD_LAST_MODIFIED_TIME ? std::string("present")
                                                              : sfmt("blob len=%zu ", it.blob.size()) + blob_class(file, it.blob);
                break;
            default: vt = sfmt("vt%u", it.vt); break;
        }
        out.push_back(prefix + " " + source_guid_name(it.key, false) + " -> 00000000 " + vt + " " + val);
    }
}

class MfSourceFixture : public FakeByteStreamFixture {
protected:
    void SetUp() override {
        FakeByteStreamFixture::SetUp();
        char tmpl[] = "/tmp/vitreo_mfsrc_XXXXXX";
        ASSERT_NE(::mkdtemp(tmpl), nullptr);
        root = tmpl;
        io = std::make_shared<HostMfFileIo>(root);
        mgr.services().files = io;
    }
    void TearDown() override {
        FakeByteStreamFixture::TearDown();
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }

    /// A Vitreo file byte stream over the generated container @p name.
    GuestAddr file_stream(const std::string& name) {
        const auto& f = mediatest::container(name);
        FILE* fp = std::fopen((root + "/" + name).c_str(), "wb");
        EXPECT_NE(fp, nullptr);
        if (!fp) return 0;
        std::fwrite(f.bytes.data(), 1, f.bytes.size(), fp);
        std::fclose(fp);
        std::u16string path = u"C:\\";
        for (char c : name) path.push_back(static_cast<char16_t>(c));
        const GuestAddr po = out_ptr();
        if (mgr.byte_streams().create_file(marshaler, 1, 0, 0, put_wstr(path), po) != S_OK_HR) return 0;
        return static_cast<GuestAddr>(rd_ptr(po));
    }

    struct Opened {
        u32 hr{0};
        std::shared_ptr<MfMediaSourceObject> src;
        GuestAddr cell{0};
    };
    /// A media source over @p byte_stream (sniffed container), as the
    /// byte-stream handlers will make it. Keeps the caller's reference on the
    /// stream.
    Opened open_on(GuestAddr bs) {
        Opened o;
        o.hr = MfMediaSourceObject::open(mgr, marshaler, bs, vitreo::media::ContainerKind::Unknown, o.src, o.cell);
        return o;
    }
    Opened open(const std::string& name) {
        const GuestAddr bs = file_stream(name);
        Opened o = open_on(bs);
        if (bs) (void)mgr.table().release(marshaler, bs);
        return o;
    }

    // ---- event and sample capture in the probe's notation ------------------
    struct Run {
        std::shared_ptr<MfMediaSourceObject> src;
        GuestAddr cell{0};
        std::vector<GuestAddr> streams;  // by PD index (cells, one reference each)
        std::vector<u32> ids;
        std::vector<bool> ended, pending;
        std::string source_events;
        std::vector<std::string> stream_events;
        std::vector<std::vector<std::string>> rows;  // sample rows per stream
        std::vector<bool> video;
        GuestAddr pd{0};  ///< the run's presentation descriptor (one reference)
    };

    static std::string event_name(u32 t) {
        static const std::map<u32, const char*> n = {
            {0, "MEUnknown"}, {1, "MEError"}, {201, "MESourceStarted"}, {202, "MEStreamStarted"},
            {203, "MESourceSeeked"}, {204, "MEStreamSeeked"}, {205, "MENewStream"}, {206, "MEUpdatedStream"},
            {207, "MESourceStopped"}, {208, "MEStreamStopped"}, {209, "MESourcePaused"}, {210, "MEStreamPaused"},
            {211, "MEEndOfPresentation"}, {212, "MEEndOfStream"}, {213, "MEMediaSample"}, {214, "MEStreamTick"},
            {217, "MESourceRateChanged"}};
        auto it = n.find(t);
        return it == n.end() ? sfmt("ME%u", t) : it->second;
    }
    std::string pv_text(GuestAddr pv) {
        const u16 vt = memory.read_u16(pv).value();
        if (vt == 0) return "VT_EMPTY";
        if (vt == 20) return sfmt("VT_I8=%lld", static_cast<long long>(rd64(pv + 8)));
        if (vt == 3) return sfmt("VT_I4=%d", static_cast<i32>(rd32(pv + 8)));
        if (vt == 5) {
            double d;
            const u64 b = rd64(pv + 8);
            std::memcpy(&d, &b, 8);
            return sfmt("VT_R8=%g", d);
        }
        if (vt == 4) return "VT_R4";
        if (vt == 13) return "VT_UNKNOWN";
        return sfmt("vt%u", vt);
    }
    // IMFMediaEvent slots (mfobjects.h: IMFAttributes 33, GetType 33, GetExtendedType 34, GetStatus 35, GetValue 36).
    struct Ev {
        u32 type{0}, status{0};
        GuestAddr pv{0};
        GuestAddr punk{0};
        std::string pv_text;
    };
    bool get_event(GuestAddr gen, MfIface iface, Ev& e) {
        const GuestAddr out = out_ptr();
        if (hr(iface, gen, 3, {1 /* MF_EVENT_FLAG_NO_WAIT */, out}) != S_OK_HR) return false;
        const GuestAddr ev = static_cast<GuestAddr>(rd_ptr(out));
        const GuestAddr pt = alloc(4), ps = alloc(4), pv = alloc(24, 8);
        (void)hr(MfIface::MediaEvent, ev, 33, {pt});
        (void)hr(MfIface::MediaEvent, ev, 35, {ps});
        fill(pv, 24, 0);
        (void)hr(MfIface::MediaEvent, ev, 36, {pv});
        e.type = rd32(pt);
        e.status = rd32(ps);
        e.pv = pv;
        e.pv_text = pv_text(pv);
        e.punk = memory.read_u16(pv).value() == 13 ? static_cast<GuestAddr>(rd_ptr(pv + 8)) : 0;
        (void)mgr.table().release(marshaler, ev);
        return true;
    }
    int index_of(Run& r, GuestAddr stream_cell) {
        auto st = mgr.table().find_as<MfMediaStreamObject>(stream_cell);
        if (!st) return -1;
        for (usize i = 0; i < r.ids.size(); ++i)
            if (r.ids[i] == st->sd_id()) return static_cast<int>(i);
        return -1;
    }
    void append(std::string& to, const std::string& t) { to += (to.empty() ? "" : " ") + t; }

    std::string sample_row(Run& r, int idx, GuestAddr sample_cell) {
        auto s = mgr.samples().find(sample_cell);
        if (!s) return "null";
        auto opt = [](bool has, const std::string& v) { return has ? v : std::string("none"); };
        const auto t = s->sample_time(), d = s->sample_duration();
        const auto dts = s->attrs.get_u64(mfsrc::MFSampleExtension_DecodeTimestamp);
        const auto clean = s->attrs.get_u32(mfsrc::MFSampleExtension_CleanPoint);
        const auto disc = s->attrs.get_u32(mfsrc::MFSampleExtension_Discontinuity);
        const auto nalu = s->attrs.get(mfsrc::MF_NALU_LENGTH_INFORMATION);
        const auto tok = s->attrs.get(mfsrc::MFSampleExtension_Token);
        std::vector<u8> data;
        for (GuestAddr b : s->buffers()) {
            GuestAddr p = 0;
            u32 mx = 0, cur = 0;
            if (mgr.buffers().lock_any(marshaler, b, p, &mx, &cur) != S_OK_HR) continue;
            auto bytes = read_bytes(p, cur);
            (void)mgr.buffers().unlock_any(marshaler, b);
            data.insert(data.end(), bytes.begin(), bytes.end());
        }
        std::string form = "raw";
        if (r.video[idx]) {
            if (data.size() >= 4 && data[0] == 0 && data[1] == 0 && (data[2] == 1 || (data[2] == 0 && data[3] == 1)))
                form = "annexb";
            else if (data.size() >= 4) {
                const u32 len = (u32{data[0]} << 24) | (u32{data[1]} << 16) | (u32{data[2]} << 8) | data[3];
                if (len + 4 <= data.size()) form = "lengthprefixed";
            }
        }
        return sfmt("time=%s dur=%s dts=%s clean=%s disc=%s len=%zu bufs=%zu nalu_info=%s token=%s attrs=%zu form=%s",
                    opt(t.has_value(), t ? std::to_string(*t) : "").c_str(),
                    opt(d.has_value(), d ? std::to_string(*d) : "").c_str(),
                    opt(dts.has_value(), dts ? std::to_string(*dts) : "").c_str(),
                    opt(clean.has_value(), clean ? std::to_string(*clean) : "").c_str(),
                    opt(disc.has_value(), disc ? std::to_string(*disc) : "").c_str(), data.size(), s->buffers().size(),
                    opt(nalu.has_value(), nalu ? std::to_string(nalu->blob.size()) : "").c_str(),
                    tok && tok->punk ? "set" : "none", s->attrs.count(), form.c_str());
    }

    /// poll_events of the probe: drains every queue once.
    int poll(Run& r, bool verbose, bool record) {
        int seen = 0;
        Ev e;
        while (get_event(r.cell, MfIface::MediaSourceEx, e)) {
            ++seen;
            std::string text;
            if (e.type == 205 || e.type == 206) {
                const int idx = index_of(r, e.punk);
                if (idx >= 0) {
                    if (r.streams[idx]) {
                        text = sfmt("%s(%d,%s)", event_name(e.type).c_str(), idx, r.streams[idx] == e.punk ? "same" : "other");
                        (void)mgr.table().release(marshaler, r.streams[idx]);
                    } else {
                        text = sfmt("%s(%d)", event_name(e.type).c_str(), idx);
                    }
                    (void)mgr.table().add_ref(e.punk);
                    r.streams[idx] = e.punk;
                    r.ended[idx] = false;
                    r.pending[idx] = false;
                } else {
                    text = event_name(e.type) + "(?)";
                }
            } else if (verbose) {
                text = sfmt("%s[%08x %s]", event_name(e.type).c_str(), e.status, e.pv_text.c_str());
            } else if (e.status != 0) {
                text = sfmt("%s[%08x]", event_name(e.type).c_str(), e.status);
            } else {
                text = event_name(e.type);
            }
            append(r.source_events, text);
            if (e.punk) (void)mgr.runtime().release(marshaler, e.punk);  // GetValue's reference
        }
        for (usize i = 0; i < r.streams.size(); ++i) {
            if (!r.streams[i]) continue;
            while (get_event(r.streams[i], MfIface::MediaStream, e)) {
                ++seen;
                if (e.type == 213) {
                    r.pending[i] = false;
                    if (sample_hook) sample_hook(static_cast<int>(i), e.punk);
                    if (record) r.rows[i].push_back(sample_row(r, static_cast<int>(i), e.punk));
                } else {
                    if (e.type == 212) r.ended[i] = true;
                    if (verbose || e.type == 214)
                        append(r.stream_events[i], sfmt("%s[%08x %s]", event_name(e.type).c_str(), e.status, e.pv_text.c_str()));
                    else if (e.status != 0)
                        append(r.stream_events[i], sfmt("%s[%08x]", event_name(e.type).c_str(), e.status));
                    else
                        append(r.stream_events[i], event_name(e.type));
                }
                if (e.punk) (void)mgr.runtime().release(marshaler, e.punk);
            }
        }
        return seen;
    }
    /// settle: poll until nothing new for @p quiet_ms (bounded by @p max_ms).
    void settle(Run& r, bool verbose, bool record, int quiet_ms = 60, int max_ms = 3000) {
        auto last = std::chrono::steady_clock::now();
        const auto end = last + std::chrono::milliseconds(max_ms);
        while (std::chrono::steady_clock::now() < end) {
            if (poll(r, verbose, record)) last = std::chrono::steady_clock::now();
            else if (std::chrono::steady_clock::now() - last > std::chrono::milliseconds(quiet_ms)) break;
            else std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    void print_events(Run& r, std::vector<std::string>& out, const std::string& prefix) {
        out.push_back(prefix + " source: " + (r.source_events.empty() ? "none" : r.source_events));
        for (usize i = 0; i < r.streams.size(); ++i) {
            if (!r.streams[i] && r.stream_events[i].empty()) continue;
            out.push_back(sfmt("%s stream %zu: ", prefix.c_str(), i) + (r.stream_events[i].empty() ? "none" : r.stream_events[i]));
        }
        r.source_events.clear();
        for (auto& s : r.stream_events) s.clear();
    }
    void print_rows(Run& r, std::vector<std::string>& out, const std::string& prefix) {
        for (usize i = 0; i < r.rows.size(); ++i) {
            const usize n = r.rows[i].size();
            if (!n) continue;
            out.push_back(sfmt("%s stream %zu samples=%zu", prefix.c_str(), i, n));
            for (usize k = 0; k < n; ++k) {
                if (n > 60 && k >= 40 && k < n - 5) {
                    if (k == 40) out.push_back(sfmt("%s stream %zu ... %zu rows", prefix.c_str(), i, n - 45));
                    continue;
                }
                out.push_back(sfmt("%s stream %zu #%zu ", prefix.c_str(), i, k) + r.rows[i][k]);
            }
            r.rows[i].clear();
        }
    }
    void run_open(Run& r, const Opened& o) {
        r.src = o.src;
        r.cell = o.cell;
        GuestAddr pd = 0;
        ASSERT_EQ(o.src->create_presentation_descriptor(marshaler, pd), S_OK_HR);
        auto pdo = mgr.table().find_as<MfPresentationDescriptorObject>(pd);
        for (const auto& s : pdo->streams()) {
            auto sd = mgr.table().find_as<MfStreamDescriptorObject>(s.sd);
            r.ids.push_back(sd->id());
            auto t = mgr.table().find_as<MfMediaTypeObject>(sd->types().at(0));
            r.video.push_back(t && t->attrs.get_guid(mfguid::MF_MT_MAJOR_TYPE) == mfguid::MFMediaType_Video);
        }
        const usize n = r.ids.size();
        r.streams.assign(n, 0);
        r.ended.assign(n, false);
        r.pending.assign(n, false);
        r.stream_events.assign(n, {});
        r.rows.assign(n, {});
        r.pd = pd;
    }
    void run_close(Run& r) {
        for (GuestAddr& s : r.streams)
            if (s) (void)mgr.table().release(marshaler, s), s = 0;
        if (r.pd) (void)mgr.table().release(marshaler, r.pd);
        r.pd = 0;
    }
    u32 start_hns(Run& r, i64 t) {
        MfAttributeStore::Item at;
        at.vt = 20;
        std::memcpy(at.raw.data(), &t, 8);
        return r.src->start(marshaler, r.pd, MfGuid{}, at);
    }
    /// IMFMediaSource::Start through its vtable slot (a NULL @p fmt / @p pv
    /// pass NULL pointers).
    u32 start_raw(Run& r, GuestAddr pd, const MfGuid* fmt, const MfAttributeStore::Item* at) {
        const GuestAddr pf = fmt ? put_guid(*fmt) : 0;
        GuestAddr pv = 0;
        if (at) {
            pv = alloc(24, 8);
            fill(pv, 24, 0);
            (void)MfAttributeStore::write_propvariant(mgr.runtime(), marshaler, pv, *at);
        }
        return hr(MfIface::MediaSourceEx, r.cell, 9, {pd, pf, pv});
    }
    /// pump_to_end of the probe: one request per stream at a time.
    void pump_to_end(Run& r, std::vector<std::string>& out, bool record = true) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (std::chrono::steady_clock::now() < end) {
            (void)poll(r, false, record);
            usize active = 0;
            for (usize i = 0; i < r.streams.size(); ++i) {
                if (!r.streams[i] || r.ended[i]) continue;
                ++active;
                if (!r.pending[i]) {
                    const u32 h = hr(MfIface::MediaStream, r.streams[i], 9, {0});
                    if (h & 0x80000000u) {
                        out.push_back(sfmt("RequestSample stream %zu -> %08x", i, h));
                        r.ended[i] = true;
                    } else {
                        r.pending[i] = true;
                    }
                }
            }
            if (!active) break;
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    }

    /// Every line of "== Source <file>" as Vitreo produces it.
    std::vector<std::string> dump_source(const std::string& file) {
        std::vector<std::string> out;
        const auto& bytes = mediatest::container(file).bytes;
        Opened o = open(file);
        out.push_back(sfmt("resolve -> %08x", o.hr));
        if (o.hr != 0) return out;
        u32 ch = 0;
        const u32 h = o.src->characteristics(ch);
        std::string chs;
        const std::pair<u32, const char*> bits[] = {{1, "MFMEDIASOURCE_IS_LIVE"}, {2, "MFMEDIASOURCE_CAN_SEEK"},
                                                    {4, "MFMEDIASOURCE_CAN_PAUSE"}, {8, "MFMEDIASOURCE_HAS_SLOW_SEEK"},
                                                    {0x80, "MFMEDIASOURCE_DOES_NOT_USE_NETWORK"}};
        for (auto [b, n] : bits)
            if (ch & b) chs += (chs.empty() ? "" : "|") + std::string(n);
        out.push_back(sfmt("GetCharacteristics -> %08x ", h) + chs);
        Run r;
        run_open(r, o);
        out.push_back(sfmt("streams -> 00000000 %zu", r.ids.size()));
        GuestAddr pd = 0;
        (void)o.src->create_presentation_descriptor(marshaler, pd);
        auto pdo = mgr.table().find_as<MfPresentationDescriptorObject>(pd);
        attr_rows(out, "pd", pdo->attrs.items(), bytes);
        const auto ss = pdo->streams();
        for (usize i = 0; i < ss.size(); ++i) {
            auto sd = mgr.table().find_as<MfStreamDescriptorObject>(ss[i].sd);
            out.push_back(sfmt("sd %zu id=%u selected=%d", i, sd->id(), ss[i].selected ? 1 : 0));
            attr_rows(out, sfmt("sd %zu", i), sd->attrs.items(), bytes);
            const auto types = sd->types();
            out.push_back(sfmt("sd %zu types -> 00000000 %zu", i, types.size()));
            for (usize k = 0; k < types.size(); ++k) {
                out.push_back(sfmt("sd %zu type %zu -> 00000000", i, k));
                attr_rows(out, sfmt("sd %zu type %zu", i, k), mgr.table().find_as<MfMediaTypeObject>(types[k])->attrs.items(),
                          bytes);
            }
            const GuestAddr cur = sd->current();
            out.push_back(cur ? sfmt("sd %zu current -> 00000000 %s", i, cur == types.at(0) ? "same" : "other")
                              : sfmt("sd %zu current -> c00d36b6 none", i));
        }
        (void)mgr.table().release(marshaler, pd);
        const u32 sh = start_hns(r, 0);
        out.push_back(sfmt("Start(VT_I8 0) -> %08x", sh));
        settle(r, true, true);
        pump_to_end(r, out);
        settle(r, false, true, 30, 500);
        print_rows(r, out, "sample");
        print_events(r, out, "events");
        run_close(r);
        out.push_back(sfmt("Shutdown -> %08x", o.src->shutdown(marshaler)));
        (void)mgr.table().release(marshaler, o.cell);
        return out;
    }

    std::string root;
    std::shared_ptr<HostMfFileIo> io;
    /// Called for every MEMediaSample poll() sees (stream index, sample cell).
    std::function<void(int, GuestAddr)> sample_hook;
};

}  // namespace vitreo::winapi::mftest
