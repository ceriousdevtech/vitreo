// SPDX-License-Identifier: LGPL-2.1-only
// The Source Reader in synchronous mode over Vitreo sources, replayed against
// tests/oracle_data/mf_reader_probe{64,32}.expected ("== Reader streams", "==
// Reader types", "== Reader sync read", "== Reader seek flush") on both ABIs.
// The readers are made with MfSourceReaderObject::create and called through their vtable slots.
#include "mf_reader_harness.hpp"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

class MfReaderSync : public MfReaderFixture {
protected:
    /// The rows of "== Reader streams" after "open av.mp4".
    std::vector<std::string> streams_rows() {
        std::vector<std::string> out;
        u32 h = 0;
        const GuestAddr r = open_reader("av.mp4", 0, &h);
        out.push_back(sfmt("open av.mp4 -> %08x", h));
        if (!r) return out;
        const std::pair<u32, const char*> sel[] = {{0, "0"}, {1, "1"}, {2, "2"}, {rs::kFirstVideo, "FIRST_VIDEO_STREAM"},
                                                   {rs::kFirstAudio, "FIRST_AUDIO_STREAM"}, {rs::kAll, "ALL_STREAMS"},
                                                   {rs::kAny, "ANY_STREAM"}, {rs::kMediaSource, "MEDIASOURCE"}};
        for (auto [i, n] : sel) {
            const GuestAddr p = alloc(4);
            (void)memory.write_u32(p, 0);
            const u32 x = rcall(r, rs::GetStreamSelection, {i, p});
            out.push_back(sfmt("GetStreamSelection(%s) -> %08x %u", n, x, rd32(p)));
        }
        const auto attr = [&](u32 stream, const MfGuid& key, GuestAddr pv) {
            fill(pv, 24, 0);
            return rcall(r, rs::GetPresentationAttribute, {stream, put_guid(key), pv});
        };
        const auto vt_name = [&](GuestAddr pv) -> std::string {
            switch (memory.read_u16(pv).value()) {
                case 0: return "VT_EMPTY";
                case 19: return "VT_UI4";
                case 21: return "VT_UI8";
                case 31: return "VT_LPWSTR";
                case 72: return "VT_CLSID";
                default: return sfmt("vt%u", memory.read_u16(pv).value());
            }
        };
        const GuestAddr pv = alloc(24, 8);
        u32 x = attr(rs::kMediaSource, mfsrc::MF_PD_DURATION, pv);
        out.push_back(sfmt("GetPresentationAttribute(MEDIASOURCE, MF_PD_DURATION) (hns) -> %08x vt=%s value=%lld", x,
                           vt_name(pv).c_str(), memory.read_u16(pv).value() == 21 ? static_cast<long long>(rd64(pv + 8)) : 0LL));
        x = attr(rs::kMediaSource, mfsrc::MF_SOURCE_READER_MEDIASOURCE_CHARACTERISTICS, pv);
        {
            const u32 c = memory.read_u16(pv).value() == 19 ? rd32(pv + 8) : 0;
            std::string t;
            const std::pair<u32, const char*> bits[] = {{1, "MFMEDIASOURCE_IS_LIVE"}, {2, "MFMEDIASOURCE_CAN_SEEK"},
                                                        {4, "MFMEDIASOURCE_CAN_PAUSE"}, {8, "MFMEDIASOURCE_HAS_SLOW_SEEK"},
                                                        {0x80, "MFMEDIASOURCE_DOES_NOT_USE_NETWORK"}};
            for (auto [b, n] : bits)
                if (c & b) t += (t.empty() ? "" : "|") + std::string(n);
            out.push_back(sfmt("GetPresentationAttribute(MEDIASOURCE, CHARACTERISTICS) -> %08x ", x) + t);
        }
        x = attr(rs::kMediaSource, mfsrc::MF_PD_MIME_TYPE, pv);
        out.push_back(sfmt("GetPresentationAttribute(MEDIASOURCE, MF_PD_MIME_TYPE) -> %08x vt=%s", x, vt_name(pv).c_str()));
        x = attr(rs::kMediaSource, mfsrc::MF_PD_TOTAL_FILE_SIZE, pv);
        out.push_back(sfmt("GetPresentationAttribute(MEDIASOURCE, MF_PD_TOTAL_FILE_SIZE) -> %08x vt=%s", x, vt_name(pv).c_str()));
        for (u32 i = 0; i < 2; ++i) {
            x = attr(i, mfsrc::MF_SD_LANGUAGE, pv);
            out.push_back(sfmt("GetPresentationAttribute(%u, MF_SD_LANGUAGE) -> %08x vt=%s", i, x, vt_name(pv).c_str()));
            x = attr(i, mfsrc::MF_SD_STREAM_NAME, pv);
            out.push_back(sfmt("GetPresentationAttribute(%u, MF_SD_STREAM_NAME) -> %08x vt=%s", i, x, vt_name(pv).c_str()));
            x = attr(i, mfguid::MF_MT_MAJOR_TYPE, pv);
            out.push_back(sfmt("GetPresentationAttribute(%u, MF_MT_MAJOR_TYPE) -> %08x %s", i, x, vt_name(pv).c_str()));
        }
        const auto service = [&](u32 stream, const MfGuid& iid) {
            const GuestAddr p = out_ptr();
            const u32 y = rcall(r, rs::GetServiceForStream, {stream, put_guid(MfGuid{}), put_guid(iid), p});
            if (y == 0) (void)mgr.runtime().release(marshaler, static_cast<GuestAddr>(rd_ptr(p)));
            return y;
        };
        out.push_back(sfmt("GetServiceForStream(MEDIASOURCE, GUID_NULL, IMFMediaSource) -> %08x",
                           service(rs::kMediaSource, mfsrc::kIidIMFMediaSource)));
        out.push_back(sfmt("GetServiceForStream(FIRST_VIDEO, IMFTransform) before decoder -> %08x",
                           service(rs::kFirstVideo, mft::IID_IMFTransform)));
        (void)set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12);
        out.push_back(sfmt("GetServiceForStream(FIRST_VIDEO, IMFTransform) after NV12 set -> %08x",
                           service(rs::kFirstVideo, mft::IID_IMFTransform)));
        out.push_back(sfmt("SetStreamSelection(ALL_STREAMS, FALSE) -> %08x", rcall(r, rs::SetStreamSelection, {rs::kAll, 0})));
        Read a = read(r, rs::kAny);
        out.push_back(sfmt("ReadSample(ANY) with nothing selected -> %08x flags=%s sample=%s", a.hr, flag_text(a.flags).c_str(),
                           a.sample ? "set" : "null"));
        drop(a);
        a = read(r, 0);
        out.push_back(sfmt("ReadSample(0) deselected -> %08x flags=%s sample=%s", a.hr, flag_text(a.flags).c_str(),
                           a.sample ? "set" : "null"));
        drop(a);
        out.push_back(sfmt("SetStreamSelection(5, TRUE) -> %08x", rcall(r, rs::SetStreamSelection, {5, 1})));
        release_reader(r);
        return out;
    }

    std::vector<std::string> types_rows() {
        std::vector<std::string> out;
        GuestAddr r = open_reader("av.mp4");
        if (!r) return out;
        for (u32 s = 0; s < 2; ++s) {
            for (u32 i = 0; i < 4; ++i) {
                const GuestAddr p = out_ptr();
                const u32 x = rcall(r, rs::GetNativeMediaType, {s, i, p});
                const GuestAddr t = x == 0 ? static_cast<GuestAddr>(rd_ptr(p)) : 0;
                out.push_back(type_row(sfmt("GetNativeMediaType(%u, %u)", s, i), x, t));
                if (t) (void)mgr.table().release(marshaler, t);
                if (x) break;
            }
            const GuestAddr pn = out_ptr(), pc = out_ptr();
            (void)rcall(r, rs::GetNativeMediaType, {s, 0, pn});
            const u32 x = rcall(r, rs::GetCurrentMediaType, {s, pc});
            const GuestAddr n = static_cast<GuestAddr>(rd_ptr(pn)), c = static_cast<GuestAddr>(rd_ptr(pc));
            bool same = false;
            if (x == 0) same = MfAttributeStore::compare_items(items(n), items(c), 1 /*MATCH_ALL_ITEMS*/).value_or(false);
            out.push_back(sfmt("GetCurrentMediaType(%u) before set equals native -> %08x %d", s, x, same ? 1 : 0));
            (void)mgr.table().release(marshaler, n);
            if (x == 0) (void)mgr.table().release(marshaler, c);
        }
        struct Case {
            MfGuid major, sub;
            const char* n;
        };
        const Case cases[] = {
            {mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12, "NV12"}, {mfguid::MFMediaType_Video, mft::MFVideoFormat_RGB32, "RGB32"},
            {mfguid::MFMediaType_Video, mft::MFVideoFormat_YUY2, "YUY2"}, {mfguid::MFMediaType_Video, mft::MFVideoFormat_I420, "I420"},
            {mfguid::MFMediaType_Video, mft::MFVideoFormat_IYUV, "IYUV"}, {mfguid::MFMediaType_Video, mft::MFVideoFormat_YV12, "YV12"},
            {mfguid::MFMediaType_Video, kMfVideoFormatMP43, "MP43 (unsupported)"},
            {mfguid::MFMediaType_Audio, mfguid::MFAudioFormat_Float, "Float"},
            {mfguid::MFMediaType_Audio, mfguid::MFAudioFormat_PCM, "PCM"},
            {mfguid::MFMediaType_Audio, mft::MFAudioFormat_MP3, "MP3 (unsupported)"},
        };
        for (const auto& c : cases) {
            const u32 stream = c.major == mfguid::MFMediaType_Video ? rs::kFirstVideo : rs::kFirstAudio;
            const u32 x = set_type(r, stream, c.major, c.sub);
            out.push_back(sfmt("SetCurrentMediaType(%s) -> %08x", c.n, x));
            if (x == 0) {
                out.push_back(current_row(sfmt("current after %s", c.n), r, stream));
                out.push_back(transforms_row(c.n, r, stream));
            }
        }
        release_reader(r);
        r = open_reader("av.mp4", attrs({u32_item(mfsrc::MF_READWRITE_DISABLE_CONVERTERS, 1)}));
        out.push_back(sfmt("DISABLE_CONVERTERS: SetCurrentMediaType(FIRST_VIDEO, RGB32) -> %08x",
                           set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_RGB32)));
        out.push_back(sfmt("DISABLE_CONVERTERS: SetCurrentMediaType(FIRST_VIDEO, NV12) -> %08x",
                           set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12)));
        out.push_back(transforms_row("DISABLE_CONVERTERS NV12", r, rs::kFirstVideo));
        release_reader(r);
        r = open_reader("av.mp4", attrs({u32_item(mfsrc::MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, 1)}));
        out.push_back(sfmt("ENABLE_VIDEO_PROCESSING: SetCurrentMediaType(FIRST_VIDEO, RGB32) -> %08x",
                           set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_RGB32)));
        out.push_back(current_row("ENABLE_VIDEO_PROCESSING current", r, rs::kFirstVideo));
        out.push_back(transforms_row("RGB32+VP", r, rs::kFirstVideo));
        out.push_back(sfmt("RemoveAllTransformsForStream(FIRST_VIDEO) -> %08x",
                           rcall(r, rs::RemoveAllTransformsForStream, {rs::kFirstVideo})));
        out.push_back(transforms_row("after RemoveAll", r, rs::kFirstVideo));
        {
            // MFTEnumEx(MFT_CATEGORY_VIDEO_PROCESSOR)'s first activate.
            const GuestAddr ppp = out_ptr(), pn = alloc(4);
            (void)mgr.transform_enum().enum_ex(marshaler, mft::MFT_CATEGORY_VIDEO_PROCESSOR, 0x40 | 0x10 | 0x1, 0, 0, ppp, pn);
            const u32 n = rd32(pn);
            const GuestAddr arr = static_cast<GuestAddr>(rd_ptr(ppp));
            const GuestAddr act = n ? static_cast<GuestAddr>(rd_ptr(arr)) : 0;
            out.push_back(sfmt("AddTransformForStream(FIRST_VIDEO, video processor activate) -> %08x",
                               act ? rcall(r, rs::AddTransformForStream, {rs::kFirstVideo, act}) : 0xDEADu));
            for (u32 i = 0; i < n; ++i) (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(arr + i * ptr_size())));
        }
        out.push_back(transforms_row("after AddTransform", r, rs::kFirstVideo));
        {
            const GuestAddr pn = out_ptr(), pf = alloc(4);
            (void)rcall(r, rs::GetNativeMediaType, {rs::kFirstVideo, 0, pn});
            const GuestAddr n = static_cast<GuestAddr>(rd_ptr(pn));
            (void)memory.write_u32(pf, 0xCC);
            const u32 x = rcall(r, rs::SetNativeMediaType, {rs::kFirstVideo, n, pf});
            out.push_back(sfmt("SetNativeMediaType(FIRST_VIDEO, native 0) -> %08x %u", x, rd32(pf)));
            (void)mgr.table().release(marshaler, n);
        }
        release_reader(r);
        return out;
    }

    std::vector<std::string> open_decoded_rows(const std::string& file, GuestAddr& r) {
        r = open_reader(file);
        if (r) {
            (void)set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12);
            (void)set_type(r, rs::kFirstAudio, mfguid::MFMediaType_Audio, mfguid::MFAudioFormat_Float);
        }
        return {};
    }

    /// The av.mp4 ANY_STREAM reads to the end, per stream: (flags, ts) rows,
    /// the video barcodes, and the EOS order.
    struct AnyRun {
        std::vector<std::string> rows[2];
        std::vector<int> barcodes;
        std::vector<u32> eos_order;
        std::string after_eos;
        bool ordered{true};
    };
    AnyRun any_run(GuestAddr r) {
        AnyRun a;
        i64 last_v = -1;
        for (int i = 0; i < 400; ++i) {
            Read x = read(r, rs::kAny);
            if (x.hr) {
                ADD_FAILURE() << sfmt("ReadSample(ANY) %d -> %08x", i, x.hr);
                break;
            }
            if (x.flags & 2) {
                a.eos_order.push_back(x.stream);
                drop(x);
                if (a.eos_order.size() == 2) break;
                continue;
            }
            if (x.stream > 1) break;
            a.rows[x.stream].push_back(sfmt("flags=%s ts=%lld", flag_text(x.flags).c_str(), static_cast<long long>(x.ts)));
            if (x.stream == 1) {
                a.barcodes.push_back(barcode(r, 1, x.sample));
                if (x.ts < last_v) a.ordered = false;
                last_v = x.ts;
            }
            drop(x);
        }
        Read x = read(r, rs::kAny);
        a.after_eos = sfmt("%08x flags=%s sample=%s", x.hr, flag_text(x.flags).c_str(), x.sample ? "set" : "null");
        drop(x);
        return a;
    }

    /// "== Reader sync read" after the av.mp4 ANY rows (replayed per stream
    /// by SyncReadRowsReplay).
    std::vector<std::string> sync_read_rows() {
        std::vector<std::string> out;
        GuestAddr r = 0;
        open_decoded_rows("v.mp4", r);
        if (r) {
            read_all(out, "v.mp4 stream 0", r, 0, 100);
            const GuestAddr pidx = alloc(4), pts = alloc(8), ps = out_ptr();
            u32 x = rcall(r, rs::ReadSample, {0, 0, pidx, 0, pts, ps});
            out.push_back(sfmt("ReadSample NULL pdwStreamFlags (sync) -> %08x", x));
            Read d = read(r, 0, 1);
            out.push_back(sfmt("ReadSample(0, CONTROLF_DRAIN) after EOS -> %08x", d.hr));
            drop(d);
            release_reader(r);
        }
        open_decoded_rows("v.mp4", r);
        if (r) {
            for (int i = 0; i < 3; ++i) {
                Read x = read(r, 0);
                drop(x);
            }
            int n = 0;
            for (int i = 0; i < 40; ++i) {
                Read x = read(r, 0, 1);
                if (x.sample) ++n;
                drop(x);
                if ((x.hr & 0x80000000u) || (x.flags & 2)) {
                    out.push_back(sfmt("CONTROLF_DRAIN mid-stream: samples=%d end flags=%s", n, flag_text(x.flags).c_str()));
                    break;
                }
            }
            release_reader(r);
        }
        return out;
    }
    std::string first_video(const std::string& tag, GuestAddr r) {
        const GuestAddr out = out_ptr();
        bool compressed = false;
        if (rcall(r, rs::GetCurrentMediaType, {rs::kFirstVideo, out}) == 0) {
            const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
            const auto sub = mfconv::get_guid(items(t), mfguid::MF_MT_SUBTYPE);
            compressed = sub == mft::MFVideoFormat_H264 || sub == mft::MFVideoFormat_HEVC;
            (void)mgr.table().release(marshaler, t);
        }
        Read x = read(r, rs::kFirstVideo);
        std::string row = sfmt("%s first video (hns) -> %08x flags=%s ts=%lld", tag.c_str(), x.hr, flag_text(x.flags).c_str(),
                               static_cast<long long>(x.ts));
        if (!compressed) row += sfmt(" barcode=%d", x.sample ? barcode(r, x.stream, x.sample) : -1);
        drop(x);
        return row;
    }
    u32 seek(GuestAddr r, const MfGuid& fmt, u16 vt, i64 pos) {
        const GuestAddr pv = alloc(24, 8);
        fill(pv, 24, 0);
        (void)memory.write_u16(pv, vt);
        if (vt == 20) (void)memory.write_u64(pv + 8, static_cast<u64>(pos));
        else (void)memory.write_u32(pv + 8, static_cast<u32>(pos));
        return rcall(r, rs::SetCurrentPosition, {put_guid(fmt), pv});
    }
    GuestAddr decoded(const std::string& file) {
        GuestAddr r = 0;
        open_decoded_rows(file, r);
        return r;
    }
    /// "== Reader seek flush" as Vitreo produces it.
    std::vector<std::string> seek_rows() {
        static const MfGuid bad = mf_guid(0x7a1c0401, 0x5555, 0x4e4e, 0x9f, 0x9f, 1, 2, 3, 4, 5, 6);
        std::vector<std::string> out;
        auto row = [&](const std::string& n, u32 h) { out.push_back(sfmt("%s -> %08x", n.c_str(), h)); };
        GuestAddr r = decoded("v.mp4");
        row("SetCurrentPosition(GUID_NULL, VT_I8 0.5 s)", seek(r, MfGuid{}, 20, 5000000));
        out.push_back(first_video("after seek 0.5 s", r));
        row("SetCurrentPosition(GUID_NULL, VT_I4)", seek(r, MfGuid{}, 3, 0));
        out.push_back(first_video("after failed VT_I4 seek", r));
        row("SetCurrentPosition(10 s, beyond duration)", seek(r, MfGuid{}, 20, 100000000));
        out.push_back(first_video("after failed seek beyond duration", r));
        row("SetCurrentPosition(GUID_NULL, VT_I8 0)", seek(r, MfGuid{}, 20, 0));
        out.push_back(first_video("after seek 0", r));
        release_reader(r);
        r = decoded("v.mp4");
        row("fresh reader SetCurrentPosition(10 s, beyond duration)", seek(r, MfGuid{}, 20, 100000000));
        out.push_back(first_video("fresh reader after failed seek beyond duration", r));
        release_reader(r);
        r = decoded("v.mp4");
        out.push_back(first_video("before unsupported time format seek", r));
        row("SetCurrentPosition(probe time format)", seek(r, bad, 20, 0));
        out.push_back(first_video("after unsupported time format seek", r));
        release_reader(r);
        r = decoded("v.mp4");
        out.push_back(first_video("before unsupported time format seek then seek 0", r));
        row("SetCurrentPosition(probe time format) then", seek(r, bad, 20, 0));
        row("SetCurrentPosition(GUID_NULL, VT_I8 0) after it", seek(r, MfGuid{}, 20, 0));
        out.push_back(first_video("after unsupported time format seek then seek 0", r));
        release_reader(r);
        const std::pair<u32, const char*> fl[] = {{rs::kFirstVideo, "FIRST_VIDEO"}, {rs::kAll, "ALL_STREAMS"}};
        for (auto [st, n] : fl) {
            r = decoded("v.mp4");
            out.push_back(first_video(sfmt("decoded: before Flush(%s)", n), r));
            row(sfmt("decoded: Flush(%s) sync", n), rcall(r, rs::Flush, {st}));
            out.push_back(first_video(sfmt("decoded: after Flush(%s)", n), r));
            release_reader(r);
        }
        r = decoded("v.mp4");
        out.push_back(first_video("decoded: before Flush(FIRST_VIDEO) then seek 0", r));
        row("decoded: Flush(FIRST_VIDEO) sync, then", rcall(r, rs::Flush, {rs::kFirstVideo}));
        row("decoded: SetCurrentPosition(GUID_NULL, VT_I8 0) after Flush", seek(r, MfGuid{}, 20, 0));
        out.push_back(first_video("decoded: after Flush(FIRST_VIDEO) then seek 0", r));
        release_reader(r);
        r = decoded("v.mp4");
        row("decoded: Flush(FIRST_VIDEO) sync before any read", rcall(r, rs::Flush, {rs::kFirstVideo}));
        out.push_back(first_video("decoded: after Flush(FIRST_VIDEO) before any read", r));
        release_reader(r);
        r = open_reader("v.mp4");
        for (int i = 0; i < 3; ++i) {
            Read x = read(r, rs::kFirstVideo);
            out.push_back(sfmt("native H264: read %d before Flush (hns) -> %08x flags=%s ts=%lld", i, x.hr, flag_text(x.flags).c_str(),
                               static_cast<long long>(x.ts)));
            drop(x);
        }
        row("native H264: Flush(FIRST_VIDEO) sync", rcall(r, rs::Flush, {rs::kFirstVideo}));
        out.push_back(first_video("native H264: after Flush(FIRST_VIDEO)", r));
        release_reader(r);
        return out;
    }
    u32 total_len(GuestAddr sample) {
        u32 n = 0;
        if (auto so = mgr.samples().find(sample)) (void)so->total_length(marshaler, n);
        return n;
    }
    i64 duration_of(GuestAddr sample) {
        auto so = mgr.samples().find(sample);
        return so ? so->sample_duration().value_or(0) : 0;
    }
    std::vector<std::string> converter_rows() {
        std::vector<std::string> out;
        u32 h = 0;
        GuestAddr r = open_reader("v1080.mp4", attrs({u32_item(mfsrc::MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, 1)}), &h);
        out.push_back(sfmt("open v1080.mp4 ENABLE_VIDEO_PROCESSING -> %08x", h));
        if (r) {
            out.push_back(sfmt("SetCurrentMediaType(RGB32) -> %08x", set_type(r, 0, mfguid::MFMediaType_Video, mft::MFVideoFormat_RGB32)));
            out.push_back(current_row("v1080 RGB32 current", r, 0));
            {
                const GuestAddr o = out_ptr();
                (void)rcall(r, rs::GetCurrentMediaType, {0, o});
                const GuestAddr t = static_cast<GuestAddr>(rd_ptr(o));
                bool has = false;
                for (const auto& it : items(t)) has = has || it.key == mfguid::MF_MT_MINIMUM_DISPLAY_APERTURE;
                out.push_back(std::string("v1080 RGB32 MF_MT_MINIMUM_DISPLAY_APERTURE -> 00000000 ") + (has ? "present" : "absent(c00d36e6)"));
                (void)mgr.table().release(marshaler, t);
            }
            Read x = read(r, 0);
            out.push_back(sfmt("v1080 RGB32 first read -> %08x flags=%s len=%u", x.hr, flag_text(x.flags).c_str(), total_len(x.sample)));
            drop(x);
            out.push_back(current_row("v1080 RGB32 current after first read", r, 0));
            release_reader(r);
        }
        r = open_reader("a.m4a");
        if (r) {
            const GuestAddr t = partial(mfguid::MFMediaType_Audio, mfguid::MFAudioFormat_PCM);
            auto obj = mgr.table().find_as<MfMediaTypeObject>(t);
            obj->attrs.set_u32(marshaler, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, 44100);
            obj->attrs.set_u32(marshaler, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            out.push_back(sfmt("a.m4a SetCurrentMediaType(PCM16 44100) -> %08x", rcall(r, rs::SetCurrentMediaType, {0, 0, t})));
            (void)mgr.table().release(marshaler, t);
            out.push_back(current_row("a.m4a current", r, 0));
            out.push_back(transforms_row("a.m4a PCM16 44100", r, 0));
            for (int i = 0; i < 3; ++i) {
                Read x = read(r, 0);
                out.push_back(sfmt("a.m4a read %d (hns) -> %08x flags=%s ts=%lld dur=%lld len=%u", i, x.hr, flag_text(x.flags).c_str(),
                                   static_cast<long long>(x.ts), static_cast<long long>(duration_of(x.sample)), total_len(x.sample)));
                drop(x);
            }
            release_reader(r);
        }
        return out;
    }
};

TEST_P(MfReaderSync, StreamRowsReplay) {
    expect_section(streams_rows(), rec("mf_reader_probe").section("Reader streams"), "Reader streams");
}

TEST_P(MfReaderSync, TypeRowsReplay) {
    expect_section(types_rows(), rec("mf_reader_probe").section("Reader types"), "Reader types");
}

TEST_P(MfReaderSync, SyncReadRowsReplay) {
    // The v.mp4 rows line by line.
    auto want = rec("mf_reader_probe").section("Reader sync read");
    std::vector<std::string> tail;
    for (const auto& l : want)
        if (l.rfind("ReadSample(ANY) #", 0) != 0 && l.rfind("av.mp4 ANY", 0) != 0) tail.push_back(l);
    expect_section(sync_read_rows(), tail, "Reader sync read");
}

// The av.mp4 ANY_STREAM rows, per stream. Deviation: the interleave of
// ANY_STREAM reads follows each decoder's output latency; Vitreo feeds the
// stream whose next sample comes first in decode order and returns outputs in
// the order they were produced, so the recorded "#0..#5" order (a0, a1, v0,
// a2, a3, a4) is not reproduced with Vitreo's decoders (v0 is out after one
// access unit, Windows' after two). What each stream delivers, in what order,
// with which flags and times, and the end of each stream are replayed.
TEST_P(MfReaderSync, AnyStreamRowsReplayPerStream) {
    const auto want = rec("mf_reader_probe").section("Reader sync read");
    std::vector<std::string> first[2];
    for (const auto& l : want) {
        if (l.rfind("ReadSample(ANY) #", 0) != 0) continue;
        const auto sp = l.find("stream="), fp = l.find(" flags="), tp = l.find(" sample=");
        const u32 st = static_cast<u32>(std::stoul(l.substr(sp + 7)));
        first[st].push_back(l.substr(fp + 1, tp - fp - 1));
    }
    GuestAddr r = open_reader("av.mp4");
    ASSERT_NE(r, 0u);
    ASSERT_EQ(set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12), 0u);
    ASSERT_EQ(set_type(r, rs::kFirstAudio, mfguid::MFMediaType_Audio, mfguid::MFAudioFormat_Float), 0u);
    AnyRun a = any_run(r);
    for (u32 st = 0; st < 2; ++st) {
        ASSERT_GE(a.rows[st].size(), first[st].size());
        for (usize i = 0; i < first[st].size(); ++i) EXPECT_EQ(a.rows[st][i], first[st][i]) << "stream " << st << " #" << i;
    }
    // Recorded "av.mp4 ANY after read #5: video=23 audio=58 ... barcodes=1,...,23"
    // after 1 video and 5 audio reads: 24 and 63 in all, barcodes 0..23.
    EXPECT_EQ(a.rows[1].size(), 24u);
    EXPECT_EQ(a.rows[0].size(), 63u);
    std::vector<int> bc(24);
    for (int i = 0; i < 24; ++i) bc[i] = i;
    EXPECT_EQ(a.barcodes, bc);
    EXPECT_TRUE(a.ordered);
    // "EOS read: stream=1 ..." then "stream=0", then "read after EOS -> 00000000
    // flags=MF_SOURCE_READERF_ENDOFSTREAM sample=null".
    EXPECT_EQ(a.eos_order, (std::vector<u32>{1, 0}));
    EXPECT_EQ(a.after_eos, "00000000 flags=MF_SOURCE_READERF_ENDOFSTREAM sample=null");
}

// "== Reader seek flush" except the four BLOCKS rows (decision 2), which
// MfReaderSync.BlocksRowsContinueInVitreo owns.
TEST_P(MfReaderSync, SeekRowsReplay) {
    auto want = rec("mf_reader_probe").section("Reader seek flush");
    auto got = seek_rows();
    ASSERT_EQ(got.size(), want.size());
    std::vector<std::string> g, w;
    for (usize i = 0; i < want.size(); ++i) {
        if (want[i].find("BLOCKS") != std::string::npos) continue;
        g.push_back(got[i]);
        w.push_back(want[i]);
    }
    expect_section(g, w, "Reader seek flush");
}

// BLOCKS on Windows (mf_reader_probe): Vitreo continues. After a refused time
// format nothing changed, so the read continues with the next frame; after a
// sync Flush the decoder restarts on the next key frame (v.mp4: access unit
// 12, barcode 12).
TEST_P(MfReaderSync, BlocksRowsContinueInVitreo) {
    auto want = rec("mf_reader_probe").section("Reader seek flush");
    auto got = seek_rows();
    ASSERT_EQ(got.size(), want.size());
    std::vector<std::string> blocks;
    for (usize i = 0; i < want.size(); ++i)
        if (want[i].find("BLOCKS") != std::string::npos) blocks.push_back(got[i]);
    const std::vector<std::string> vitreo = {
        "after unsupported time format seek first video (hns) -> 00000000 flags=0 ts=1000000 barcode=1",
        "after unsupported time format seek then seek 0 first video (hns) -> 00000000 flags=0 ts=666666 barcode=0",
        "decoded: after Flush(FIRST_VIDEO) first video (hns) -> 00000000 flags=0 ts=4666666 barcode=12",
        "decoded: after Flush(ALL_STREAMS) first video (hns) -> 00000000 flags=0 ts=4666666 barcode=12",
    };
    EXPECT_EQ(blocks, vitreo);
}

// "== Reader converters". The a.m4a reads through the resampler: the
// lengths and durations of reads 1 and 2 replay; read 0 carries one more
// output frame than Windows' (911 vs 910 frames at 44100 Hz), the head
// alignment of design decision 9 (the resampler's leading samples, user
// confirmation pending), and every later timestamp is shifted by it.
TEST_P(MfReaderSync, ConverterRowsReplay) {
    auto got = converter_rows();
    auto want = rec("mf_reader_probe").section("Reader converters");
    ASSERT_EQ(got.size(), want.size());
    std::vector<std::string> g, w;
    for (usize i = 0; i < want.size(); ++i) {
        if (want[i].rfind("a.m4a read ", 0) == 0) continue;
        g.push_back(got[i]);
        w.push_back(want[i]);
    }
    expect_section(g, w, "Reader converters");
    const auto field = [](const std::string& l, const std::string& k) {
        const auto p = l.find(k + "=");
        return std::stoll(l.substr(p + k.size() + 1));
    };
    for (usize i = 0; i < want.size(); ++i) {
        if (want[i].rfind("a.m4a read ", 0) != 0) continue;
        const bool first = want[i].rfind("a.m4a read 0", 0) == 0;
        EXPECT_EQ(field(got[i], "flags"), field(want[i], "flags")) << got[i];
        EXPECT_NEAR(field(got[i], "len"), field(want[i], "len"), first ? 4 : 0) << got[i];
        EXPECT_NEAR(field(got[i], "dur"), field(want[i], "dur"), first ? 227 : 1) << got[i];
        EXPECT_NEAR(field(got[i], "ts"), field(want[i], "ts"), 227) << got[i];
    }
}

// Every reader, its source, chains and samples are gone after the last
// release (no object of the table left behind).
TEST_P(MfReaderSync, ReleaseLeavesNoObjects) {
    const usize before = mgr.live_object_count();
    {
        GuestAddr r = open_reader("av.mp4");
        ASSERT_NE(r, 0u);
        ASSERT_EQ(set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12), 0u);
        ASSERT_EQ(set_type(r, rs::kFirstAudio, mfguid::MFMediaType_Audio, mfguid::MFAudioFormat_Float), 0u);
        for (int i = 0; i < 10; ++i) {
            Read x = read(r, rs::kAny);
            EXPECT_EQ(x.hr, 0u);
            drop(x);
        }
        release_reader(r);
    }
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == before; })) << mgr.live_object_count() << " vs " << before;
}

INSTANTIATE_TEST_SUITE_P(, MfReaderSync, ::testing::Bool(), bits_name);

}  // namespace
