// SPDX-License-Identifier: LGPL-2.1-only
// Test harness for the Source Reader. Makes readers over Vitreo sources
// (MfSourceReaderObject::create over HostReaderSource), calls them through
// their vtable slots as the guest does, and prints what
// tools/oracle_probe/mf_reader_probe.c / mf_m5_reader_sections.c print, in
// their notation, so recorded sections compare line by line.
#pragma once

#include "mf_oracle_replay.hpp"
#include "mf_source_harness.hpp"
#include "media/mf_test_media.hpp"
#include "winapi/media/mfplat/mf_transform_catalogue.hpp"
#include "winapi/media/mfreadwrite/mf_source_reader.hpp"
#include "winapi/media/mft/mft_builtin_converters.hpp"
#include "winapi/media/mft/mft_builtin_decoders.hpp"

namespace vitreo::winapi::mftest {

// IMFSourceReader(Ex) slots (mfreadwrite.h).
namespace rs {
inline constexpr u32 GetStreamSelection = 3, SetStreamSelection = 4, GetNativeMediaType = 5, GetCurrentMediaType = 6,
                     SetCurrentMediaType = 7, SetCurrentPosition = 8, ReadSample = 9, Flush = 10,
                     GetServiceForStream = 11, GetPresentationAttribute = 12, SetNativeMediaType = 13,
                     AddTransformForStream = 14, RemoveAllTransformsForStream = 15, GetTransformForStream = 16;
inline constexpr u32 kAny = 0xFFFFFFFEu, kAll = 0xFFFFFFFEu, kFirstVideo = 0xFFFFFFFCu, kFirstAudio = 0xFFFFFFFDu,
                     kMediaSource = 0xFFFFFFFFu;
}  // namespace rs

inline const MfGuid kMfVideoFormatMP43 = mf_guid(0x3334504d, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);

class MfReaderFixture : public MfSourceFixture {
protected:
    void SetUp() override {
        MfSourceFixture::SetUp();
        ASSERT_EQ(seed_inbox_transforms(*mgr.services().registry), 0u);
        register_builtin_decoders(mgr);
        register_builtin_converters(mgr);
    }
    void TearDown() override {
        for (GuestAddr r : readers) release_reader(r);
        readers.clear();
        MfSourceFixture::TearDown();
    }

    /// A guest IMFAttributes (MFCreateAttributes) holding @p items.
    GuestAddr attrs(const std::vector<MfAttributeStore::Item>& items) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::Attributes, out), S_OK_HR);
        const GuestAddr a = static_cast<GuestAddr>(rd_ptr(out));
        auto obj = mgr.table().find_as<MfAttributeObject>(a);
        for (const auto& it : items) obj->attrs.set(marshaler, it);
        return a;
    }
    static MfAttributeStore::Item u32_item(const MfGuid& k, u32 v) {
        MfAttributeStore::Item it;
        it.key = k;
        it.vt = kVtUi4;
        it.u32v = v;
        return it;
    }
    static MfAttributeStore::Item unk_item(const MfGuid& k, GuestAddr p) {
        MfAttributeStore::Item it;
        it.key = k;
        it.vt = kVtUnknown;
        it.punk = p;
        return it;
    }

    /// A reader over a Vitreo source for @p file (0 on failure, @p hr_out the HRESULT).
    GuestAddr open_reader(const std::string& file, GuestAddr attributes = 0, u32* hr_out = nullptr) {
        Opened o = open(file);
        if (o.hr != 0) {
            if (hr_out) *hr_out = o.hr;
            return 0;
        }
        auto host = HostReaderSource::make(mgr, marshaler, o.src, o.cell);
        (void)mgr.table().release(marshaler, o.cell);  // the reader's source holds it now
        GuestAddr r = 0;
        const u32 h = MfSourceReaderObject::create(mgr, marshaler, host, attributes, true, r);
        if (hr_out) *hr_out = h;
        if (r) readers.push_back(r);
        return r;
    }
    void release_reader(GuestAddr r) {
        auto it = std::find(readers.begin(), readers.end(), r);
        if (it != readers.end()) readers.erase(it);
        if (r) (void)release(MfIface::SourceReaderEx, r);
    }

    u32 rcall(GuestAddr r, u32 slot, std::vector<u64> args) { return hr(MfIface::SourceReaderEx, r, slot, std::move(args)); }

    GuestAddr partial(const MfGuid& major, const MfGuid& sub) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::MediaType, out), S_OK_HR);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
        auto obj = mgr.table().find_as<MfMediaTypeObject>(t);
        obj->attrs.set_guid(marshaler, mfguid::MF_MT_MAJOR_TYPE, major);
        obj->attrs.set_guid(marshaler, mfguid::MF_MT_SUBTYPE, sub);
        return t;
    }
    u32 set_type(GuestAddr r, u32 stream, const MfGuid& major, const MfGuid& sub) {
        const GuestAddr t = partial(major, sub);
        const u32 h = rcall(r, rs::SetCurrentMediaType, {stream, 0, t});
        (void)mgr.table().release(marshaler, t);
        return h;
    }

    static std::string reader_guid_name(const MfGuid& g) {
        using namespace mfguid;
        static const std::vector<std::pair<MfGuid, const char*>> names = {
            {MFAudioFormat_AAC, "MFAudioFormat_AAC"}, {MFAudioFormat_PCM, "MFAudioFormat_PCM"},
            {MFAudioFormat_Float, "MFAudioFormat_Float"}, {mft::MFAudioFormat_MP3, "MFAudioFormat_MP3"},
            {mft::MFVideoFormat_H264, "MFVideoFormat_H264"}, {mft::MFVideoFormat_HEVC, "MFVideoFormat_HEVC"},
            {mft::MFVideoFormat_NV12, "MFVideoFormat_NV12"}, {mft::MFVideoFormat_YUY2, "MFVideoFormat_YUY2"},
            {mft::MFVideoFormat_I420, "MFVideoFormat_I420"}, {mft::MFVideoFormat_IYUV, "MFVideoFormat_IYUV"},
            {mft::MFVideoFormat_YV12, "MFVideoFormat_YV12"}, {mft::MFVideoFormat_RGB32, "MFVideoFormat_RGB32"},
            {mft::MFVideoFormat_P010, "MFVideoFormat_P010"}, {mft::MFVideoFormat_ARGB32, "MFVideoFormat_ARGB32"},
            {mft::MFT_CATEGORY_VIDEO_DECODER, "MFT_CATEGORY_VIDEO_DECODER"},
            {mft::MFT_CATEGORY_AUDIO_DECODER, "MFT_CATEGORY_AUDIO_DECODER"},
            {mft::MFT_CATEGORY_AUDIO_EFFECT, "MFT_CATEGORY_AUDIO_EFFECT"},
            {mft::MFT_CATEGORY_VIDEO_EFFECT, "MFT_CATEGORY_VIDEO_EFFECT"},
            {mft::MFT_CATEGORY_VIDEO_PROCESSOR, "MFT_CATEGORY_VIDEO_PROCESSOR"}, {MfGuid{}, "GUID_NULL"},
        };
        for (const auto& [k, n] : names)
            if (k == g) return n;
        return source_guid_name(g, false);
    }
    static std::string flag_text(u32 f) {
        if (f == 0) return "0";
        static const std::pair<u32, const char*> bits[] = {
            {0x1, "MF_SOURCE_READERF_ERROR"}, {0x2, "MF_SOURCE_READERF_ENDOFSTREAM"},
            {0x4, "MF_SOURCE_READERF_NEWSTREAM"}, {0x10, "MF_SOURCE_READERF_NATIVEMEDIATYPECHANGED"},
            {0x20, "MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED"}, {0x100, "MF_SOURCE_READERF_STREAMTICK"},
            {0x200, "MF_SOURCE_READERF_ALLEFFECTSREMOVED"}};
        std::string s;
        for (auto [b, n] : bits)
            if (f & b) s += (s.empty() ? "" : "|") + std::string(n);
        return s;
    }
    std::vector<MfAttributeStore::Item> items(GuestAddr obj) {
        u32 h = 0;
        auto it = MfAttributeStore::read_any(mgr.runtime(), marshaler, obj, h);
        return it ? *it : std::vector<MfAttributeStore::Item>{};
    }
    /// type_row of mf_reader_probe.c.
    std::string type_row(const std::string& name, u32 h, GuestAddr t) {
        if (h != 0 || !t) return sfmt("%s -> %08x", name.c_str(), h);
        const auto it = items(t);
        auto u32v = [&](const MfGuid& k) { return mfconv::get_u32(it, k).value_or(0); };
        const u64 fs = mfconv::get_u64(it, mfguid::MF_MT_FRAME_SIZE).value_or(0);
        const auto* sh = mfconv::find(it, mfguid::MF_MT_MPEG_SEQUENCE_HEADER);
        const auto* ud = mfconv::find(it, mfguid::MF_MT_USER_DATA);
        const auto payload = mfconv::get_u32(it, mfguid::MF_MT_AAC_PAYLOAD_TYPE);
        return sfmt("%s -> %08x %s size=%ux%u stride=%d sample=%u rate=%u ch=%u bits=%u seqhdr=%s userdata=%s payload=%d",
                    name.c_str(), h, reader_guid_name(mfconv::get_guid(it, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{})).c_str(),
                    static_cast<u32>(fs >> 32), static_cast<u32>(fs), static_cast<i32>(u32v(mfguid::MF_MT_DEFAULT_STRIDE)),
                    u32v(mfguid::MF_MT_SAMPLE_SIZE), u32v(mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND),
                    u32v(mfguid::MF_MT_AUDIO_NUM_CHANNELS), u32v(mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE),
                    sh && !sh->blob.empty() ? "present" : "absent", ud && !ud->blob.empty() ? "present" : "absent",
                    payload ? static_cast<int>(*payload) : -1);
    }
    std::string current_row(const std::string& name, GuestAddr r, u32 stream) {
        const GuestAddr out = out_ptr();
        const u32 h = rcall(r, rs::GetCurrentMediaType, {stream, out});
        const GuestAddr t = h == 0 ? static_cast<GuestAddr>(rd_ptr(out)) : 0;
        std::string s = type_row(name, h, t);
        if (t) (void)mgr.table().release(marshaler, t);
        return s;
    }
    /// transforms_row of mf_reader_probe.c (@p with_end: mf_m5_reader_sections' " end=%08x").
    std::string transforms_row(const std::string& name, GuestAddr r, u32 stream, bool with_end = false) {
        std::string list;
        u32 i = 0, end = 0;
        for (; i < 8; ++i) {
            const GuestAddr pcat = alloc(16), pt = out_ptr();
            const u32 h = rcall(r, rs::GetTransformForStream, {stream, i, pcat, pt});
            if (h != 0) {
                end = h;
                break;
            }
            MfGuid cat{}, clsid{};
            (void)MfAttributeStore::read_guid(marshaler, pcat, cat);
            const GuestAddr t = static_cast<GuestAddr>(rd_ptr(pt));
            const GuestAddr pa = out_ptr();
            if (mgr.runtime().call(marshaler, t, 8, std::vector<u64>{t, pa}.data(), 2) == 0) {
                const GuestAddr a = static_cast<GuestAddr>(rd_ptr(pa));
                for (const auto& it : items(a))
                    if (it.key == mft::MFT_TRANSFORM_CLSID_Attribute) clsid = it.guid;
                (void)mgr.runtime().release(marshaler, a);
            }
            (void)mgr.runtime().release(marshaler, t);
            list += (i ? "," : "") + reader_guid_name(cat) + "/" + reader_guid_name(clsid);
        }
        std::string s = sfmt("%s transforms: count=%u [", name.c_str(), i) + list + "]";
        if (with_end) s += sfmt(" end=%08x", end);
        return s;
    }

    struct Read {
        u32 hr{0}, stream{0xCC}, flags{0};
        i64 ts{-1};
        GuestAddr sample{0};
    };
    Read read(GuestAddr r, u32 stream, u32 control = 0) {
        Read x;
        const GuestAddr pidx = alloc(4), pfl = alloc(4), pts = alloc(8), ps = out_ptr();
        ASSERT_WRITE(memory.write_u32(pidx, 0xCC));
        ASSERT_WRITE(memory.write_u32(pfl, 0));
        ASSERT_WRITE(memory.write_u64(pts, static_cast<u64>(-1)));
        x.hr = rcall(r, rs::ReadSample, {stream, control, pidx, pfl, pts, ps});
        x.stream = rd32(pidx);
        x.flags = rd32(pfl);
        x.ts = static_cast<i64>(rd64(pts));
        x.sample = static_cast<GuestAddr>(rd_ptr(ps));
        return x;
    }
    void drop(Read& x) {
        if (x.sample) (void)mgr.runtime().release(marshaler, x.sample);
        x.sample = 0;
    }
    static void ASSERT_WRITE(const VoidResult& r) { EXPECT_TRUE(r.is_ok()); }

    bool is_video(GuestAddr r, u32 stream) {
        const GuestAddr out = out_ptr();
        if (rcall(r, rs::GetCurrentMediaType, {stream, out}) != 0) return false;
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
        const bool v = mfconv::get_guid(items(t), mfguid::MF_MT_MAJOR_TYPE) == mfguid::MFMediaType_Video;
        (void)mgr.table().release(marshaler, t);
        return v;
    }
    /// sample_barcode of mf_reader_probe.c.
    int barcode(GuestAddr r, u32 stream, GuestAddr sample) {
        const GuestAddr out = out_ptr();
        u32 w = 0, stride = 0;
        bool p010 = false;
        if (rcall(r, rs::GetCurrentMediaType, {stream, out}) == 0) {
            const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
            const auto it = items(t);
            w = static_cast<u32>(mfconv::get_u64(it, mfguid::MF_MT_FRAME_SIZE).value_or(0) >> 32);
            stride = mfconv::get_u32(it, mfguid::MF_MT_DEFAULT_STRIDE).value_or(w);
            p010 = mfconv::get_guid(it, mfguid::MF_MT_SUBTYPE) == mft::MFVideoFormat_P010;
            (void)mgr.table().release(marshaler, t);
        }
        auto so = mgr.samples().find(sample);
        if (!so || so->buffers().empty()) return -2;
        GuestAddr p = 0;
        u32 mx = 0, cur = 0;
        const GuestAddr b = so->buffers()[0];
        if (mgr.buffers().lock_any(marshaler, b, p, &mx, &cur) != S_OK_HR) return -2;
        const auto bytes = read_bytes(p, cur);
        (void)mgr.buffers().unlock_any(marshaler, b);
        return mediatest::read_barcode(bytes.data(), stride, w, p010);
    }

    /// read_all of mf_reader_probe.c.
    void read_all(std::vector<std::string>& out, const std::string& tag, GuestAddr r, u32 stream, int max) {
        int eos_seen = 0, video = 0, audio = 0, ticks = 0, ordered = 1;
        i64 last_v = -1;
        std::string vb;
        for (int i = 0; i < max; ++i) {
            Read x = read(r, stream);
            if (x.hr & 0x80000000u) {
                out.push_back(sfmt("%s ReadSample %d -> %08x", tag.c_str(), i, x.hr));
                break;
            }
            if (x.flags & 0x100) ++ticks;
            if (x.flags & 0x2) {
                out.push_back(sfmt("%s EOS read: stream=%u flags=%s sample=%s", tag.c_str(), x.stream, flag_text(x.flags).c_str(),
                                   x.sample ? "set" : "null"));
                ++eos_seen;
                if ((stream == rs::kAny && eos_seen >= 2) || stream != rs::kAny) {
                    drop(x);
                    break;
                }
            }
            if (x.sample) {
                if (is_video(r, x.stream)) {
                    const int bc = barcode(r, x.stream, x.sample);
                    if (vb.size() < 180) vb += (video ? "," : "") + std::to_string(bc);
                    if (x.ts < last_v) ordered = 0;
                    last_v = x.ts;
                    ++video;
                } else {
                    ++audio;
                }
                drop(x);
            }
        }
        Read x = read(r, stream);
        out.push_back(sfmt("%s read after EOS -> %08x flags=%s sample=%s", tag.c_str(), x.hr, flag_text(x.flags).c_str(),
                           x.sample ? "set" : "null"));
        drop(x);
        out.push_back(sfmt("%s: video=%d audio=%d ticks=%d video_pts_ordered=%d barcodes=", tag.c_str(), video, audio, ticks,
                           ordered) + vb);
    }

    /// Compares @p got with the recorded section, line by line.
    void expect_section(const std::vector<std::string>& got, const std::vector<std::string>& want, const std::string& what) {
        const usize n = std::max(got.size(), want.size());
        int bad = 0;
        for (usize i = 0; i < n; ++i) {
            const std::string g = i < got.size() ? got[i] : "<missing>";
            const std::string w = i < want.size() ? want[i] : "<extra>";
            if (g != w && bad++ < 40) ADD_FAILURE() << what << " line " << i << "\n  vitreo:   " << g << "\n  recorded: " << w;
        }
    }
    Recording rec(const std::string& probe) { return Recording::load(probe, is64 ? 64 : 32); }

    std::vector<GuestAddr> readers;
};

}  // namespace vitreo::winapi::mftest
