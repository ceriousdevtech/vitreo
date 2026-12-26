// Test helper: drives a decoder MFT through its IMFTransform slots exactly as
// the winoracle probes do (tools/oracle_probe/mf_video_mft_probe.c run_stream
// / pull_outputs / drain / log_change / output_type_rows, and
// mf_m3_decoder_probe.c), over the in-tree test media, printing rows in the
// probes' grammar so a test can compare them with the recordings literally.
#pragma once

#include "mf_oracle_replay.hpp"
#include "mf_platform_fixture.hpp"
#include "media/mf_test_media.hpp"

#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "winapi/media/mft/mft_video_decoder.hpp"

#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace vitreo::winapi::mftest {

// IMFTransform slots.
enum : u32 {
    kTGetStreamLimits = 3, kTGetStreamCount, kTGetStreamIDs, kTGetInputStreamInfo, kTGetOutputStreamInfo,
    kTGetAttributes, kTGetInputStreamAttributes, kTGetOutputStreamAttributes, kTDeleteInputStream,
    kTAddInputStreams, kTGetInputAvailableType, kTGetOutputAvailableType, kTSetInputType, kTSetOutputType,
    kTGetInputCurrentType, kTGetOutputCurrentType, kTGetInputStatus, kTGetOutputStatus, kTSetOutputBounds,
    kTProcessEvent, kTProcessMessage, kTProcessInput, kTProcessOutput,
};

inline std::string hex8(u32 v) {
    char b[16];
    std::snprintf(b, sizeof b, "%08x", v);
    return b;
}

class MftFixture : public MfPlatformFixture {
protected:
    // ---- objects ----------------------------------------------------------------
    GuestAddr make_video_mft(const MftVideoProfile& p) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(MfVideoDecoderMft::create(mgr, p, marshaler, mft::IID_IMFTransform, out), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    u32 T(GuestAddr t, u32 slot, std::vector<u64> args = {}) { return hr(MfIface::Transform, t, slot, std::move(args)); }

    GuestAddr new_type(const mfconv::Items& items) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::MediaType, out), S_OK_HR);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
        mgr.table().find_as<MfAttributeObject>(t)->attrs.assign(marshaler, items);
        return t;
    }
    mfconv::Items items_of(GuestAddr type) { return mgr.table().find_as<MfAttributeObject>(type)->attrs.items(); }
    GuestAddr video_in_type(const MfGuid& sub, u32 w, u32 h, bool rate) {
        mfconv::Items t;
        mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, sub);
        if (w || h) mfconv::put_pair(t, mfguid::MF_MT_FRAME_SIZE, w, h);
        if (rate) mfconv::put_pair(t, mfguid::MF_MT_FRAME_RATE, 30, 1);
        return new_type(t);
    }
    u32 set_input(GuestAddr t, GuestAddr type, u32 flags = 0) {
        const u32 h = T(t, kTSetInputType, {0, type, flags});
        if (type) (void)release(MfIface::MediaType, type);
        return h;
    }
    /// The first available output type whose subtype is @p want (any when null).
    u32 set_output_subtype(GuestAddr t, const MfGuid* want, u32 flags = 0) {
        for (u32 i = 0; i < 32; ++i) {
            const GuestAddr out = out_ptr();
            const u32 h = T(t, kTGetOutputAvailableType, {0, i, out});
            if (h != S_OK_HR) return h;
            const GuestAddr type = static_cast<GuestAddr>(rd_ptr(out));
            auto st = mfconv::get_guid(items_of(type), mfguid::MF_MT_SUBTYPE);
            if (!want || (st && *st == *want)) {
                const u32 s = T(t, kTSetOutputType, {0, type, flags});
                (void)release(MfIface::MediaType, type);
                return s;
            }
            (void)release(MfIface::MediaType, type);
        }
        return kMfENoMoreTypes;
    }
    u32 configure(GuestAddr t, const MfGuid& sub, u32 w, u32 h, const MfGuid& out) {
        const u32 hr_in = set_input(t, video_in_type(sub, w, h, true));
        if (hr_in != S_OK_HR) return hr_in;
        return set_output_subtype(t, &out);
    }
    std::optional<mfconv::Items> current(GuestAddr t, bool input) {
        const GuestAddr out = out_ptr();
        if (T(t, input ? kTGetInputCurrentType : kTGetOutputCurrentType, {0, out}) != S_OK_HR) return std::nullopt;
        const GuestAddr type = static_cast<GuestAddr>(rd_ptr(out));
        auto items = items_of(type);
        (void)release(MfIface::MediaType, type);
        return items;
    }

    // ---- attribute text (mf_probe_common.h attr_value_text) -------------------------
    static std::string guid_text(const MfGuid& g) {
        static const std::vector<std::pair<MfGuid, const char*>> names = {
            {mfguid::MFMediaType_Video, "MFMediaType_Video"}, {mfguid::MFMediaType_Audio, "MFMediaType_Audio"},
            {mft::MFVideoFormat_NV12, "MFVideoFormat_NV12"}, {mft::MFVideoFormat_YV12, "MFVideoFormat_YV12"},
            {mft::MFVideoFormat_IYUV, "MFVideoFormat_IYUV"}, {mft::MFVideoFormat_I420, "MFVideoFormat_I420"},
            {mft::MFVideoFormat_YUY2, "MFVideoFormat_YUY2"}, {mft::MFVideoFormat_P010, "MFVideoFormat_P010"},
            {mft::MFVideoFormat_AYUV, "MFVideoFormat_AYUV"}, {mft::MFVideoFormat_Y210, "MFVideoFormat_Y210"},
            {mft::MFVideoFormat_Y410, "MFVideoFormat_Y410"}, {mft::MFVideoFormat_H264, "MFVideoFormat_H264"},
            {mft::MFVideoFormat_H264_ES, "MFVideoFormat_H264_ES"}, {mft::MFVideoFormat_HEVC, "MFVideoFormat_HEVC"},
            {mft::MFVideoFormat_HEVC_ES, "MFVideoFormat_HEVC_ES"}, {mft::MFAudioFormat_Float, "MFAudioFormat_Float"},
            {mft::MFAudioFormat_PCM, "MFAudioFormat_PCM"}, {mft::MFAudioFormat_AAC, "MFAudioFormat_AAC"},
            {mft::MFAudioFormat_MP3, "MFAudioFormat_MP3"}, {mft::MFAudioFormat_MPEG, "MFAudioFormat_MPEG"},
        };
        for (const auto& [k, n] : names)
            if (k == g) return n;
        return "unnamed";
    }
    static std::string attr_text(const mfconv::Items& items, const MfGuid& key) {
        const auto* it = mfconv::find(items, key);
        if (!it) return "absent(c00d36e6)";
        char b[160];
        switch (it->vt) {
            case kVtUi4:
                if (key == mfguid::MF_MT_ORIGINAL_4CC) {
                    std::string s;
                    for (int i = 0; i < 4; ++i) s += static_cast<char>((it->u32v >> (8 * i)) & 0xFF);
                    return "u32=fourcc:" + s;
                }
                std::snprintf(b, sizeof b, "u32=%u", it->u32v);
                return b;
            case kVtUi8:
                std::snprintf(b, sizeof b, "u64=%u,%u", static_cast<u32>(it->u64v >> 32), static_cast<u32>(it->u64v));
                return b;
            case kVtClsid: return "guid=" + guid_text(it->guid);
            case kVtBlob:
                if ((key == mfguid::MF_MT_MINIMUM_DISPLAY_APERTURE || key == mfguid::MF_MT_GEOMETRIC_APERTURE ||
                     key == mfguid::MF_MT_PAN_SCAN_APERTURE) && it->blob.size() >= 16) {
                    i16 x, y;
                    i32 w, h;
                    std::memcpy(&x, it->blob.data() + 2, 2);
                    std::memcpy(&y, it->blob.data() + 6, 2);
                    std::memcpy(&w, it->blob.data() + 8, 4);
                    std::memcpy(&h, it->blob.data() + 12, 4);
                    std::snprintf(b, sizeof b, "area x=%d y=%d w=%d h=%d", x, y, w, h);
                    return b;
                }
                std::snprintf(b, sizeof b, "blob len=%zu", it->blob.size());
                return b;
            default:
                std::snprintf(b, sizeof b, "type=%u", it->vt);
                return b;
        }
    }
    /// mf_video_mft_probe output_type_rows: "<prefix> current <KEY> -> 00000000 <text>".
    std::vector<std::string> output_type_rows(GuestAddr t, const std::string& prefix) {
        static const std::vector<std::pair<MfGuid, const char*>> keys = {
            {mfguid::MF_MT_SUBTYPE, "MF_MT_SUBTYPE"}, {mfguid::MF_MT_FRAME_SIZE, "MF_MT_FRAME_SIZE"},
            {mfguid::MF_MT_DEFAULT_STRIDE, "MF_MT_DEFAULT_STRIDE"}, {mfguid::MF_MT_SAMPLE_SIZE, "MF_MT_SAMPLE_SIZE"},
            {mfguid::MF_MT_MINIMUM_DISPLAY_APERTURE, "MF_MT_MINIMUM_DISPLAY_APERTURE"},
            {mfguid::MF_MT_GEOMETRIC_APERTURE, "MF_MT_GEOMETRIC_APERTURE"},
            {mfguid::MF_MT_PAN_SCAN_APERTURE, "MF_MT_PAN_SCAN_APERTURE"},
            {mfguid::MF_MT_INTERLACE_MODE, "MF_MT_INTERLACE_MODE"},
            {mfguid::MF_MT_PIXEL_ASPECT_RATIO, "MF_MT_PIXEL_ASPECT_RATIO"}, {mfguid::MF_MT_FRAME_RATE, "MF_MT_FRAME_RATE"},
            {mfguid::MF_MT_VIDEO_PRIMARIES, "MF_MT_VIDEO_PRIMARIES"}, {mfguid::MF_MT_TRANSFER_FUNCTION, "MF_MT_TRANSFER_FUNCTION"},
            {mfguid::MF_MT_YUV_MATRIX, "MF_MT_YUV_MATRIX"}, {mfguid::MF_MT_VIDEO_NOMINAL_RANGE, "MF_MT_VIDEO_NOMINAL_RANGE"},
            {mfguid::MF_MT_VIDEO_CHROMA_SITING, "MF_MT_VIDEO_CHROMA_SITING"},
        };
        std::vector<std::string> rows;
        auto cur = current(t, false);
        if (!cur) return {prefix + " GetOutputCurrentType -> c00d6d60"};
        for (const auto& [k, n] : keys) rows.push_back(prefix + " current " + n + " -> 00000000 " + attr_text(*cur, k));
        return rows;
    }

    // ---- samples -----------------------------------------------------------------
    GuestAddr mem_buffer(const u8* bytes, usize n, u32 max = 0) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.buffers().create_memory(marshaler, max ? max : std::max<u32>(1, static_cast<u32>(n)), out), S_OK_HR);
        const GuestAddr b = static_cast<GuestAddr>(rd_ptr(out));
        if (n) {
            auto obj = mgr.table().find_as<MfBufferObject>(b);
            GuestAddr data = 0;
            EXPECT_EQ(obj->lock(marshaler, data), S_OK_HR);
            EXPECT_TRUE(memory.write_bytes(data, bytes, n).is_ok());
            (void)obj->unlock(marshaler);
            EXPECT_EQ(obj->set_current_length(static_cast<u32>(n)), S_OK_HR);
        }
        return b;
    }
    GuestAddr new_sample() {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.samples().create(marshaler, out), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    void add_buffer(GuestAddr s, GuestAddr b) {
        EXPECT_EQ(hr(MfIface::Sample, s, 42, {b}), S_OK_HR);  // AddBuffer
        (void)release(MfIface::MediaBuffer, b);
    }
    void set_time(GuestAddr s, i64 t) {
        std::vector<u64> a;
        push64(a, static_cast<u64>(t));
        EXPECT_EQ(hr(MfIface::Sample, s, 36, a), S_OK_HR);
    }
    void set_duration(GuestAddr s, i64 d) {
        std::vector<u64> a;
        push64(a, static_cast<u64>(d));
        EXPECT_EQ(hr(MfIface::Sample, s, 38, a), S_OK_HR);
    }
    /// mf_probe_common.h au_sample: one AU, time, duration, CleanPoint, DecodeTimestamp.
    GuestAddr au_sample(const mediatest::EsStream& s, usize i, i64 dur) {
        const auto& a = s.aus[i];
        const GuestAddr smp = new_sample();
        add_buffer(smp, mem_buffer(s.bytes.data() + a.offset, a.size));
        set_time(smp, a.pts);
        set_duration(smp, dur);
        auto obj = mgr.table().find_as<MfSampleObject>(smp);
        obj->attrs.set_u32(marshaler, mft::MFSampleExtension_CleanPoint, a.key ? 1 : 0);
        obj->attrs.set_u64(marshaler, mft::MFSampleExtension_DecodeTimestamp, static_cast<u64>(a.dts));
        return smp;
    }
    u32 process_input(GuestAddr t, GuestAddr smp) { return T(t, kTProcessInput, {0, smp, 0}); }
    /// One ProcessOutput with @p sample; returns {hr, dwStatus}.
    std::pair<u32, u32> process_output(GuestAddr t, GuestAddr sample, u32 flags = 0, bool null_status = false) {
        const u32 sz = is64 ? 32 : 16;
        const GuestAddr db = alloc(sz);
        fill(db, sz, 0);
        EXPECT_TRUE(marshaler.write_ptr(db + (is64 ? 8 : 4), sample).is_ok());
        const GuestAddr st = null_status ? 0 : out_ptr();
        const u32 h = T(t, kTProcessOutput, {flags, 1, db, st});
        return {h, rd32(db + (is64 ? 16 : 8))};
    }
    u32 out_size(GuestAddr t) {
        const GuestAddr info = alloc(12);
        fill(info, 12, 0);
        (void)T(t, kTGetOutputStreamInfo, {0, info});
        const u32 s = rd32(info + 4);
        return s ? s : 4u << 20;
    }

    // ---- frame facts (mf_video_mft_probe frame_hook) --------------------------------
    struct FrameLog {
        std::string tag;
        bool print{false};
        std::vector<int> barcodes;
        std::vector<std::string> rows;
        std::vector<std::string> changes;  // "WxH" per renegotiation
    };
    int barcode_of(GuestAddr t, GuestAddr smp) {
        auto cur = current(t, false);
        if (!cur) return -1;
        const auto st = mfconv::get_guid(*cur, mfguid::MF_MT_SUBTYPE);
        const auto fs = mfconv::get_u64(*cur, mfguid::MF_MT_FRAME_SIZE);
        const u32 stride = mfconv::get_u32(*cur, mfguid::MF_MT_DEFAULT_STRIDE).value_or(0);
        auto s = mgr.table().find_as<MfSampleObject>(smp);
        if (!s || s->buffers().empty()) return -2;
        auto b = mgr.table().find_as<MfBufferObject>(s->buffers()[0]);
        GuestAddr data = 0;
        if (!b || b->lock(marshaler, data) != S_OK_HR) return -2;
        const u32 len = b->current_length();
        std::vector<u8> bytes(len);
        if (len) EXPECT_TRUE(memory.read_bytes(data, bytes.data(), len).is_ok());
        (void)b->unlock(marshaler);
        const bool p010 = st && *st == mft::MFVideoFormat_P010;
        if (bytes.size() < u64{stride} * 16) return -1;
        return mediatest::read_barcode(bytes.data(), stride, fs ? static_cast<u32>(*fs >> 32) : 0, p010);
    }
    void frame_hook(GuestAddr t, FrameLog& f, u32 status, GuestAddr smp) {
        const int bc = barcode_of(t, smp);
        const usize index = f.barcodes.size();
        f.barcodes.push_back(bc);
        if (!f.print) return;
        auto s = mgr.table().find_as<MfSampleObject>(smp);
        auto tm = s->sample_time();
        auto du = s->sample_duration();
        auto flag = [&](const MfGuid& k) -> std::string {
            auto v = s->attrs.get_u32(k);
            return v ? (*v ? "1" : "0") : "-";
        };
        u32 len = 0;
        for (GuestAddr bc_ : s->buffers()) len += mgr.table().find_as<MfBufferObject>(bc_)->current_length();
        char b[300];
        std::snprintf(b, sizeof b,
                      "%s out %zu -> 00000000 status=%s time=%s%lld dur=%s%lld clean=%s disc=%s interlaced=%s corrupt=%s "
                      "buffers=%zu len=%u barcode=%d",
                      f.tag.c_str(), index, status ? "nonzero" : "0", tm ? "" : "unset:", static_cast<long long>(tm.value_or(0)),
                      du ? "" : "unset:", static_cast<long long>(du.value_or(0)),
                      flag(mft::MFSampleExtension_CleanPoint).c_str(), flag(mft::MFSampleExtension_Discontinuity).c_str(),
                      flag(mft::MFSampleExtension_Interlaced).c_str(), flag(mft::MFSampleExtension_FrameCorruption).c_str(),
                      s->buffers().size(), len, bc);
        f.rows.push_back(b);
    }
    void log_change(GuestAddr t, FrameLog& f) {
        auto cur = current(t, false);
        u64 fs = cur ? mfconv::get_u64(*cur, mfguid::MF_MT_FRAME_SIZE).value_or(0) : 0;
        f.changes.push_back(std::to_string(fs >> 32) + "x" + std::to_string(static_cast<u32>(fs)));
    }
    /// mf_probe_common.h pull_outputs.
    u32 pull_outputs(GuestAddr t, FrameLog& f, int max_calls) {
        for (int i = 0; i < max_calls; ++i) {
            const GuestAddr smp = new_sample();
            add_buffer(smp, mem_buffer(nullptr, 0, out_size(t)));
            auto [h, st] = process_output(t, smp);
            if (h == S_OK_HR) frame_hook(t, f, st, smp);
            (void)release(MfIface::Sample, smp);
            if (h != S_OK_HR) return h;
        }
        return S_FALSE_HR;
    }
    /// mf_video_mft_probe run_stream (renegotiating to @p out on STREAM_CHANGE).
    struct RunFacts {
        int first_notaccepting{-1}, fed{0};
    };
    RunFacts run_stream(GuestAddr t, const mediatest::EsStream& s, usize first, usize last, const MfGuid& out, FrameLog& f) {
        RunFacts rf;
        for (usize i = first; i < last; ++i) {
            const GuestAddr smp = au_sample(s, i, 333333);
            u32 h = S_OK_HR;
            for (int k = 0; k < 8; ++k) {
                h = process_input(t, smp);
                if (h != kMfENotAccepting) break;
                if (rf.first_notaccepting < 0) rf.first_notaccepting = static_cast<int>(i - first);
                const u32 po = pull_outputs(t, f, 64);
                if (po == kMfETransformStreamChange) {
                    EXPECT_EQ(set_output_subtype(t, &out), S_OK_HR);
                    log_change(t, f);
                }
            }
            if (h == S_OK_HR) ++rf.fed;
            else ADD_FAILURE() << f.tag << " ProcessInput AU " << i << " -> " << hex8(h);
            (void)release(MfIface::Sample, smp);
            u32 po = pull_outputs(t, f, 64);
            if (po == kMfETransformStreamChange) {
                EXPECT_EQ(set_output_subtype(t, &out), S_OK_HR);
                log_change(t, f);
                po = pull_outputs(t, f, 64);
            }
            EXPECT_TRUE(po == kMfETransformNeedMoreInput || po == S_FALSE_HR) << f.tag << " after AU " << i << " " << hex8(po);
        }
        return rf;
    }
    u32 pull_drain(GuestAddr t, FrameLog& f, const MfGuid& out) {
        u32 h = pull_outputs(t, f, 128);
        while (h == kMfETransformStreamChange && f.changes.size() < 8) {
            EXPECT_EQ(set_output_subtype(t, &out), S_OK_HR);
            log_change(t, f);
            h = pull_outputs(t, f, 128);
        }
        return h;
    }
    u32 drain(GuestAddr t, FrameLog& f, const MfGuid& out) {
        const u32 h = T(t, kTProcessMessage, {kMftMessageCommandDrain, 0});
        if (h != S_OK_HR) return h;
        return pull_drain(t, f, out);
    }
    /// The rows mf_video_mft_probe barcode_seq_row prints: the buffered out
    /// rows, "<tag>: stream changes=N sizes=..", "<tag>: frames=N barcodes=..".
    std::vector<std::string> seq_rows(FrameLog& f, const std::string& name) {
        std::vector<std::string> r = f.rows;
        std::string sizes;
        for (const auto& c : f.changes) sizes += (sizes.empty() ? "" : ",") + c;
        r.push_back(name + ": stream changes=" + std::to_string(f.changes.size()) + " sizes=" + (sizes.empty() ? "-" : sizes));
        std::string codes;
        for (usize i = 0; i < f.barcodes.size(); ++i) codes += (i ? "," : "") + std::to_string(f.barcodes[i]);
        r.push_back(name + ": frames=" + std::to_string(f.barcodes.size()) + " barcodes=" + codes);
        f.rows.clear();
        f.changes.clear();
        return r;
    }

    // ---- recordings ------------------------------------------------------------------
    Recording m3() { return Recording::load("mf_m3_decoder_probe", is64 ? 64 : 32); }
    Recording m0_video() { return Recording::load("mf_video_mft_probe", is64 ? 64 : 32); }
    /// Lines of @p sec that start with @p prefix, in order.
    static std::vector<std::string> lines_with(const Recording& r, const std::string& sec, const std::string& prefix) {
        std::vector<std::string> out;
        for (const auto& l : r.section(sec))
            if (l.rfind(prefix, 0) == 0) out.push_back(l);
        return out;
    }
};

}  // namespace vitreo::winapi::mftest
