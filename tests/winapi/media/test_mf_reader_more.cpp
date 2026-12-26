// SPDX-License-Identifier: LGPL-2.1-only
// The Source Reader's "== Reader more" rows of tests/oracle_data/
// mf_m5_source_probe{64,32}.expected, replayed in the probe's notation
// (tools/oracle_probe/mf_m5_reader_sections.c reader_file / reader_video_file /
// reader_more_misc), both ABIs. The section is compared chunk by chunk (one "--
// <title>" block each) so that one block's difference does not hide the others.
// Readers are made over Vitreo sources (MFCreateSourceReaderFromURL's source: the
// same resolver path, owns_source).
#include "mf_reader_harness.hpp"

#include "winapi/media/mfplat/mf_transform_enum.hpp"
#include "winapi/media/mfreadwrite/mfreadwrite_exports.hpp"
#include "winapi/media/mft/mft_constants.hpp"

#include <set>
#include <tuple>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

using Lines = std::vector<std::string>;

// mfreadwrite.h MF_READWRITE_ENABLE_AUTOFINALIZE (a sink-writer attribute the
// reader ignores).
constexpr MfGuid kReadWriteEnableAutofinalize = mf_guid(0xdd7ca129, 0x8cd1, 0x4dc5, 0x9d, 0xde, 0xce, 0x16, 0x86, 0x75, 0xde, 0x61);

class MfReaderMore : public MfReaderFixture {
protected:
    // ---- the probe's helpers ------------------------------------------------------------------
    std::string rd_type_text(GuestAddr t) {
        if (!t) return "null";
        const auto it = items(t);
        const MfGuid st = mfconv::get_guid(it, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{});
        const MfGuid mj = mfconv::get_guid(it, mfguid::MF_MT_MAJOR_TYPE).value_or(MfGuid{});
        auto u = [&](const MfGuid& k) { return mfconv::get_u32(it, k).value_or(0); };
        if (mj == mfguid::MFMediaType_Video) {
            const u64 fs = mfconv::get_u64(it, mfguid::MF_MT_FRAME_SIZE).value_or(0);
            return sfmt("%s %ux%u stride=%d sample=%u attrs=%u", reader_guid_name(st).c_str(), static_cast<u32>(fs >> 32),
                        static_cast<u32>(fs), static_cast<i32>(u(mfguid::MF_MT_DEFAULT_STRIDE)), u(mfguid::MF_MT_SAMPLE_SIZE),
                        static_cast<u32>(it.size()));
        }
        return sfmt("%s rate=%u ch=%u bits=%u block=%u attrs=%u", reader_guid_name(st).c_str(),
                    u(mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND), u(mfguid::MF_MT_AUDIO_NUM_CHANNELS),
                    u(mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE), u(mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT),
                    static_cast<u32>(it.size()));
    }
    static std::string row(const std::string& n, u32 h) { return sfmt("%s -> %08x", n.c_str(), h); }
    /// rd_read; returns the flags.
    u32 rd_read(Lines& out, const std::string& tag, GuestAddr r, u32 stream, u32 control = 0) {
        Read x = read(r, stream, control);
        if (x.sample) {
            const GuestAddr du = alloc(8), len = alloc(4), bufs = alloc(4);
            i64 dur = -1;
            if (hr(MfIface::Sample, x.sample, 37, {du}) == 0) dur = static_cast<i64>(rd64(du));
            ASSERT_WRITE(memory.write_u32(len, 0));
            ASSERT_WRITE(memory.write_u32(bufs, 0));
            (void)hr(MfIface::Sample, x.sample, 45, {len});
            (void)hr(MfIface::Sample, x.sample, 39, {bufs});
            out.push_back(sfmt("%s -> %08x stream=%u flags=%s ts=%lld dur=%lld len=%u bufs=%u", tag.c_str(), x.hr, x.stream,
                               flag_text(x.flags).c_str(), static_cast<long long>(x.ts), static_cast<long long>(dur), rd32(len),
                               rd32(bufs)));
        } else {
            out.push_back(sfmt("%s -> %08x stream=%u flags=%s ts=%lld sample=null", tag.c_str(), x.hr, x.stream,
                               flag_text(x.flags).c_str(), static_cast<long long>((x.hr & 0x80000000u) ? -1 : x.ts)));
        }
        drop(x);
        return x.flags;
    }
    GuestAddr pcm(const MfGuid& sub, u32 rate, u32 ch, u32 bits) {
        const GuestAddr t = partial(mfguid::MFMediaType_Audio, sub);
        auto o = mgr.table().find_as<MfMediaTypeObject>(t);
        if (rate) o->attrs.set_u32(marshaler, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        if (ch) o->attrs.set_u32(marshaler, mfguid::MF_MT_AUDIO_NUM_CHANNELS, ch);
        if (bits) o->attrs.set_u32(marshaler, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE, bits);
        return t;
    }
    std::string current_text(GuestAddr r, u32 stream) {
        const GuestAddr out = out_ptr();
        const u32 h = rcall(r, rs::GetCurrentMediaType, {stream, out});
        const GuestAddr t = h == 0 ? static_cast<GuestAddr>(rd_ptr(out)) : 0;
        std::string s = sfmt("%08x %s", h, h == 0 ? rd_type_text(t).c_str() : "-");
        if (t) (void)mgr.table().release(marshaler, t);
        return s;
    }
    GuestAddr host_transform(const MfGuid& clsid) {
        const GuestAddr out = out_ptr();
        auto f = mgr.transforms().host_class(clsid);
        if (!f || (*f)(marshaler, mft::IID_IMFTransform, out) != 0) return 0;
        return static_cast<GuestAddr>(rd_ptr(out));
    }

    // ---- the probe's sections -----------------------------------------------------------------
    void reader_file(Lines& out, const std::string& file) {
        out.push_back("-- " + file);
        u32 h = 0;
        GuestAddr r = open_reader(file, 0, &h);
        out.push_back(row("MFCreateSourceReaderFromURL", h));
        if (!r) return;
        for (u32 i = 0; i < 4; ++i) {
            const GuestAddr ps = alloc(4);
            const u32 hs = rcall(r, rs::GetStreamSelection, {i, ps});
            if (hs != 0) {
                out.push_back(row(sfmt("GetStreamSelection(%u)", i), hs));
                break;
            }
            out.push_back(sfmt("stream %u selected=%d", i, rd32(ps) ? 1 : 0));
            for (u32 k = 0; k < 4; ++k) {
                const GuestAddr o = out_ptr();
                const u32 hn = rcall(r, rs::GetNativeMediaType, {i, k, o});
                if (hn != 0) {
                    out.push_back(row(sfmt("GetNativeMediaType(%u, %u)", i, k), hn));
                    break;
                }
                const GuestAddr t = static_cast<GuestAddr>(rd_ptr(o));
                out.push_back(sfmt("native %u %u -> %08x %s", i, k, hn, rd_type_text(t).c_str()));
                (void)mgr.table().release(marshaler, t);
            }
            out.push_back(sfmt("current %u -> %s", i, current_text(r, i).c_str()));
        }
        for (u32 k = 0; k < 3; ++k)
            if (rd_read(out, sfmt("native read %u", k), r, rs::kFirstAudio) & 0x2) break;
        release_reader(r);
        struct Out {
            const char* name;
            MfGuid sub;
            u32 rate, ch, bits;
        };
        const Out outs[] = {
            {"Float", mfguid::MFAudioFormat_Float, 0, 0, 0},
            {"PCM", mfguid::MFAudioFormat_PCM, 0, 0, 0},
            {"PCM 44100 mono 16", mfguid::MFAudioFormat_PCM, 44100, 1, 16},
            {"Float 48000 stereo", mfguid::MFAudioFormat_Float, 48000, 2, 32},
            {"PCM 22050 6ch", mfguid::MFAudioFormat_PCM, 22050, 6, 16},
        };
        for (const Out& o : outs) {
            const GuestAddr want = pcm(o.sub, o.rate, o.ch, o.bits);
            r = open_reader(file);
            if (!r) {
                (void)mgr.table().release(marshaler, want);
                break;
            }
            out.push_back(row(std::string(o.name) + " SetCurrentMediaType", rcall(r, rs::SetCurrentMediaType, {rs::kFirstAudio, 0, want})));
            out.push_back(std::string(o.name) + " current -> " + current_text(r, rs::kFirstAudio));
            out.push_back(transforms_row(o.name, r, rs::kFirstAudio, true));
            for (u32 k = 0; k < 5; ++k)
                if (rd_read(out, sfmt("%s read %u", o.name, k), r, rs::kFirstAudio) & 0x2) break;
            (void)mgr.table().release(marshaler, want);
            release_reader(r);
        }
    }
    void reader_video_file(Lines& out, const std::string& file) {
        out.push_back("-- " + file + " video");
        u32 h = 0;
        GuestAddr r = open_reader(file, 0, &h);
        out.push_back(row("MFCreateSourceReaderFromURL", h));
        if (!r) return;
        for (u32 k = 0; k < 3; ++k) {
            const GuestAddr o = out_ptr();
            const u32 hn = rcall(r, rs::GetNativeMediaType, {rs::kFirstVideo, k, o});
            if (hn != 0) {
                out.push_back(row(sfmt("video native %u", k), hn));
                break;
            }
            const GuestAddr t = static_cast<GuestAddr>(rd_ptr(o));
            out.push_back(sfmt("video native %u -> %08x %s", k, hn, rd_type_text(t).c_str()));
            (void)mgr.table().release(marshaler, t);
        }
        for (u32 k = 0; k < 3; ++k) (void)rd_read(out, sfmt("video native read %u", k), r, rs::kFirstVideo);
        out.push_back(row("SetCurrentMediaType(NV12)", set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12)));
        out.push_back(transforms_row("NV12", r, rs::kFirstVideo, true));
        for (u32 k = 0; k < 4; ++k) (void)rd_read(out, sfmt("NV12 read %u", k), r, rs::kFirstVideo);
        out.push_back("NV12 current after reads -> " + current_text(r, rs::kFirstVideo));
        release_reader(r);
    }
    void selection(Lines& out) {
        out.push_back("-- av.mp4 selection");
        const GuestAddr r = open_reader("av.mp4");
        if (!r) return;
        out.push_back(row("SetStreamSelection(FIRST_VIDEO, FALSE)", rcall(r, rs::SetStreamSelection, {rs::kFirstVideo, 0})));
        (void)rd_read(out, "ReadSample(FIRST_VIDEO) deselected", r, rs::kFirstVideo);
        (void)rd_read(out, "ReadSample(FIRST_AUDIO)", r, rs::kFirstAudio);
        (void)rd_read(out, "ReadSample(ANY) video deselected", r, rs::kAny);
        out.push_back(row("SetStreamSelection(FIRST_AUDIO, FALSE)", rcall(r, rs::SetStreamSelection, {rs::kFirstAudio, 0})));
        (void)rd_read(out, "ReadSample(FIRST_AUDIO) deselected", r, rs::kFirstAudio);
        (void)rd_read(out, "ReadSample(ANY) none selected", r, rs::kAny);
        out.push_back(row("SetStreamSelection(FIRST_VIDEO, TRUE) mid-stream", rcall(r, rs::SetStreamSelection, {rs::kFirstVideo, 1})));
        for (int k = 0; k < 4; ++k) (void)rd_read(out, sfmt("ReadSample(ANY) after reselect %d", k), r, rs::kAny);
        out.push_back(row("SetStreamSelection(ALL, TRUE)", rcall(r, rs::SetStreamSelection, {rs::kAll, 1})));
        for (int k = 0; k < 4; ++k) (void)rd_read(out, sfmt("ReadSample(ANY) after ALL %d", k), r, rs::kAny);
        out.push_back(row("SetStreamSelection(stream 7)", rcall(r, rs::SetStreamSelection, {7, 1})));
        release_reader(r);
    }
    void gap_ticks(Lines& out) {
        out.push_back("-- gap.mp4 ticks");
        const GuestAddr r = open_reader("gap.mp4");
        if (!r) return;
        int ticks = 0, reads = 0;
        for (int k = 0; k < 400; ++k) {
            Read x = read(r, rs::kFirstAudio);
            if (x.hr & 0x80000000u) {
                out.push_back(row("gap ReadSample", x.hr));
                break;
            }
            ++reads;
            if (x.flags & 0x100) {
                ++ticks;
                out.push_back(sfmt("gap tick read %d ts=%lld sample=%s", reads, static_cast<long long>(x.ts), x.sample ? "set" : "null"));
            }
            const u32 f = x.flags;
            drop(x);
            if (f & 0x2) break;
        }
        out.push_back(sfmt("gap audio reads=%d ticks=%d", reads, ticks));
        release_reader(r);
    }
    void drain(Lines& out) {
        out.push_back("-- av.mp4 drain");
        const GuestAddr r = open_reader("av.mp4");
        if (!r) return;
        (void)rcall(r, rs::SetStreamSelection, {rs::kFirstAudio, 0});
        (void)set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12);
        for (int k = 0; k < 3; ++k) (void)rd_read(out, sfmt("decoded read %d", k), r, rs::kFirstVideo);
        for (int k = 0; k < 8; ++k)
            if (rd_read(out, sfmt("CONTROLF_DRAIN read %d", k), r, rs::kFirstVideo, 1) & 0x2) break;
        (void)rd_read(out, "read after drain EOS", r, rs::kFirstVideo);
        const GuestAddr pv = alloc(24);
        fill(pv, 24, 0);
        ASSERT_WRITE(memory.write_u16(pv, kVtI8));
        out.push_back(row("SetCurrentPosition(0) after drain", rcall(r, rs::SetCurrentPosition, {put_guid(MfGuid{}), pv})));
        (void)rd_read(out, "read after drain and seek", r, rs::kFirstVideo);
        release_reader(r);
    }
    static std::string vt_name(u16 vt) {
        switch (vt) {
            case 0: return "VT_EMPTY";
            case 19: return "VT_UI4";
            case 21: return "VT_UI8";
            case 31: return "VT_LPWSTR";
            case 72: return "VT_CLSID";
            case 13: return "VT_UNKNOWN";
            case 5: return "VT_R8";
            case 0x1011: return "VT_VECTOR|VT_UI1";
            default: return sfmt("VT_%u", vt);
        }
    }
    void presentation(Lines& out) {
        out.push_back("-- presentation attributes");
        const GuestAddr r = open_reader("av.mp4");
        if (!r) return;
        const std::pair<MfGuid, const char*> keys[] = {
            {mfsrc::MF_SOURCE_READER_MEDIASOURCE_CHARACTERISTICS, "MF_SOURCE_READER_MEDIASOURCE_CHARACTERISTICS"},
            {mfsrc::MF_PD_DURATION, "MF_PD_DURATION"}, {mfsrc::MF_PD_MIME_TYPE, "MF_PD_MIME_TYPE"},
            {mfsrc::MF_PD_TOTAL_FILE_SIZE, "MF_PD_TOTAL_FILE_SIZE"}, {mfsrc::MF_SD_PROTECTED, "MF_SD_PROTECTED"},
            {mfsrc::MF_SD_LANGUAGE, "MF_SD_LANGUAGE"}, {mfsrc::MF_SD_STREAM_NAME, "MF_SD_STREAM_NAME"},
            {mfguid::MF_MT_SUBTYPE, "MF_MT_SUBTYPE"}, {mfguid::MF_MT_FRAME_SIZE, "MF_MT_FRAME_SIZE"},
        };
        const u32 idxs[] = {rs::kMediaSource, 0, 1, rs::kFirstVideo, 5};
        for (u32 b : idxs) {
            for (const auto& [k, n] : keys) {
                const GuestAddr pv = alloc(24);
                fill(pv, 24, 0);
                const u32 h = rcall(r, rs::GetPresentationAttribute, {b, put_guid(k), pv});
                const u16 vt = memory.read_u16(pv).value_or(0);
                const std::string who = b == rs::kMediaSource ? "MEDIASOURCE" : b == rs::kFirstVideo ? "FIRST_VIDEO" : sfmt("%u", b);
                out.push_back(sfmt("GetPresentationAttribute(%s, %s) -> %08x %s%s", who.c_str(), n, h, vt_name(vt).c_str(),
                                   vt == 19 ? sfmt(" %u", rd32(pv + 8)).c_str() : ""));
            }
        }
        const auto service = [&](u32 stream, const MfGuid& svc, const MfGuid& iid) {
            const GuestAddr o = out_ptr();
            const u32 h = rcall(r, rs::GetServiceForStream, {stream, put_guid(svc), put_guid(iid), o});
            const GuestAddr p = static_cast<GuestAddr>(rd_ptr(o));
            if (h == 0 && p) (void)mgr.runtime().release(marshaler, p);
            return h;
        };
        out.push_back(row("GetServiceForStream(MEDIASOURCE, MF_RATE_CONTROL_SERVICE, IMFRateSupport)",
                          service(rs::kMediaSource, mfsrc::MF_RATE_CONTROL_SERVICE, mfsrc::kIidIMFRateSupport)));
        out.push_back(row("GetServiceForStream(MEDIASOURCE, GUID_NULL, IMFMediaSource)",
                          service(rs::kMediaSource, MfGuid{}, mfsrc::kIidIMFMediaSource)));
        out.push_back(row("GetServiceForStream(0, GUID_NULL, IMFTransform) native", service(0, MfGuid{}, mft::IID_IMFTransform)));
        release_reader(r);
    }
    void m4a(Lines& out) {
        out.push_back("-- a.m4a services and transforms");
        GuestAddr r = open_reader("a.m4a");
        if (r) {
            const GuestAddr p = pcm(mfguid::MFAudioFormat_PCM, 44100, 2, 16);
            out.push_back(row("SetCurrentMediaType(PCM 44100)", rcall(r, rs::SetCurrentMediaType, {0, 0, p})));
            (void)mgr.table().release(marshaler, p);
            const GuestAddr o = out_ptr();
            const u32 hs = rcall(r, rs::GetServiceForStream, {0, put_guid(MfGuid{}), put_guid(mft::IID_IMFTransform), o});
            const GuestAddr t = static_cast<GuestAddr>(rd_ptr(o));
            if (t) {
                MfGuid clsid{};
                const GuestAddr pa = out_ptr();
                if (mgr.runtime().call(marshaler, t, 8, std::vector<u64>{t, pa}.data(), 2) == 0) {
                    const GuestAddr a = static_cast<GuestAddr>(rd_ptr(pa));
                    for (const auto& it : items(a))
                        if (it.key == mft::MFT_TRANSFORM_CLSID_Attribute) clsid = it.guid;
                    (void)mgr.runtime().release(marshaler, a);
                }
                out.push_back(sfmt("GetServiceForStream(0, GUID_NULL, IMFTransform) after PCM 44100 -> %08x %s", hs,
                                   reader_guid_name(clsid).c_str()));
                const GuestAddr mo = out_ptr();
                fill(mo, 8, 0);
                // The probe prints the pointer before the call fills it (MSVC
                // evaluates rowt's arguments right to left): always "no".
                const u32 hq = mgr.runtime().query(marshaler, t, put_guid(mft::IID_IMediaObject), mo);
                const GuestAddr mop = static_cast<GuestAddr>(rd_ptr(mo));
                out.push_back(sfmt("  that transform QI IMediaObject -> %08x no", hq));
                if (mop) (void)mgr.runtime().release(marshaler, mop);
                (void)mgr.runtime().release(marshaler, t);
            } else {
                out.push_back(row("GetServiceForStream(0, GUID_NULL, IMFTransform) after PCM 44100", hs));
            }
            for (u32 i = 0; i < 4; ++i) {
                const GuestAddr pc = alloc(16), pt = out_ptr();
                const u32 h = rcall(r, rs::GetTransformForStream, {0, i, pc, pt});
                MfGuid cat{};
                (void)MfAttributeStore::read_guid(marshaler, pc, cat);
                out.push_back(sfmt("GetTransformForStream(0, %u) -> %08x %s", i, h, h == 0 ? reader_guid_name(cat).c_str() : "-"));
                if (h == 0) (void)mgr.runtime().release(marshaler, static_cast<GuestAddr>(rd_ptr(pt)));
            }
            {
                const GuestAddr pt = out_ptr();
                const u32 h = rcall(r, rs::GetTransformForStream, {0, 0, 0, pt});
                out.push_back(row("GetTransformForStream(0, 0, NULL category)", h));
                if (h == 0) (void)mgr.runtime().release(marshaler, static_cast<GuestAddr>(rd_ptr(pt)));
                const GuestAddr pc = alloc(16), pt9 = out_ptr();
                out.push_back(row("GetTransformForStream(9, 0)", rcall(r, rs::GetTransformForStream, {9, 0, pc, pt9})));
            }
            for (u32 i = 0; i < 3; ++i) {
                const GuestAddr o2 = out_ptr();
                if (rcall(r, rs::GetNativeMediaType, {0, i, o2}) != 0) break;
                const GuestAddr nt = static_cast<GuestAddr>(rd_ptr(o2));
                const GuestAddr fl = alloc(4);
                ASSERT_WRITE(memory.write_u32(fl, 0xCC));
                const u32 h = rcall(r, rs::SetNativeMediaType, {0, nt, fl});
                out.push_back(sfmt("SetNativeMediaType(0, native %u) -> %08x flags=0x%x", i, h, rd32(fl)));
                (void)mgr.table().release(marshaler, nt);
                out.push_back(transforms_row(sfmt("after SetNativeMediaType %u", i), r, 0, true));
            }
            {
                const GuestAddr foreign = pcm(mft::MFAudioFormat_MP3, 44100, 2, 0);
                const GuestAddr fl = alloc(4);
                ASSERT_WRITE(memory.write_u32(fl, 0xCC));
                const u32 h = rcall(r, rs::SetNativeMediaType, {0, foreign, fl});
                out.push_back(sfmt("SetNativeMediaType(0, MP3 foreign) -> %08x flags=0x%x", h, rd32(fl)));
                (void)mgr.table().release(marshaler, foreign);
                out.push_back(row("SetNativeMediaType(0, NULL)", rcall(r, rs::SetNativeMediaType, {0, 0, fl})));
            }
            {
                const GuestAddr rsm = host_transform(mft::CLSID_CResamplerMediaObject);
                out.push_back(row("AddTransformForStream(0, resampler IMFTransform)", rcall(r, rs::AddTransformForStream, {0, rsm})));
                out.push_back(transforms_row("after AddTransform resampler", r, 0, true));
                for (u32 i = 0; i < 2; ++i) (void)rd_read(out, sfmt("after AddTransform read %u", i), r, 0);
                out.push_back(row("RemoveAllTransformsForStream(0)", rcall(r, rs::RemoveAllTransformsForStream, {0})));
                out.push_back(transforms_row("after RemoveAll", r, 0, true));
                out.push_back("current after RemoveAll -> " + current_text(r, 0));
                for (u32 i = 0; i < 2; ++i) (void)rd_read(out, sfmt("after RemoveAll read %u", i), r, 0);
                // MFTEnumEx(MFT_CATEGORY_AUDIO_EFFECT, SYNCMFT | SORTANDFILTER).
                const GuestAddr ppp = out_ptr(), pn = alloc(4);
                ASSERT_WRITE(memory.write_u32(pn, 0));
                (void)mgr.transform_enum().enum_ex(marshaler, mft::MFT_CATEGORY_AUDIO_EFFECT, 0x1 | 0x40, 0, 0, ppp, pn);
                const u32 n = rd32(pn);
                const GuestAddr arr = static_cast<GuestAddr>(rd_ptr(ppp));
                const u32 ps = is64 ? 8 : 4;
                if (n) {
                    const GuestAddr act = static_cast<GuestAddr>(rd_ptr(arr));
                    out.push_back(row("AddTransformForStream(0, AUDIO_EFFECT activate)", rcall(r, rs::AddTransformForStream, {0, act})));
                    out.push_back(transforms_row("after AddTransform activate", r, 0, true));
                }
                for (u32 i = 0; i < n; ++i) (void)mgr.runtime().release(marshaler, static_cast<GuestAddr>(rd_ptr(arr + i * ps)));
                const GuestAddr vp = host_transform(mft::CLSID_VideoProcessorMFT);
                out.push_back(row("AddTransformForStream(0, video processor on audio)", rcall(r, rs::AddTransformForStream, {0, vp})));
                if (vp) (void)mgr.runtime().release(marshaler, vp);
                out.push_back(row("AddTransformForStream(0, NULL)", rcall(r, rs::AddTransformForStream, {0, 0})));
                out.push_back(row("AddTransformForStream(9, resampler)", rcall(r, rs::AddTransformForStream, {9, rsm})));
                if (rsm) (void)mgr.runtime().release(marshaler, rsm);
            }
            release_reader(r);
        }
        r = open_reader("a.m4a");
        if (r) {
            const GuestAddr rsm = host_transform(mft::CLSID_CResamplerMediaObject);
            out.push_back(row("AddTransformForStream(0, resampler) on native type", rcall(r, rs::AddTransformForStream, {0, rsm})));
            out.push_back(transforms_row("native + resampler", r, 0, true));
            if (rsm) (void)mgr.runtime().release(marshaler, rsm);
            release_reader(r);
        }
    }
    void creation(Lines& out) {
        out.push_back("-- creation attributes");
        struct A {
            const char* n;
            MfGuid k;
            int kind;
        };
        const A list[] = {
            {"MF_SOURCE_READER_MEDIASOURCE_CONFIG", mfsrc::MF_SOURCE_READER_MEDIASOURCE_CONFIG, 2},
            {"MF_SOURCE_READER_D3D11_BIND_FLAGS", mfsrc::MF_SOURCE_READER_D3D11_BIND_FLAGS, 1},
            {"MF_SOURCE_READER_PASSTHROUGH_MODE", mfsrc::MF_SOURCE_READER_PASSTHROUGH_MODE, 1},
            {"MF_SOURCE_READER_DISABLE_CAMERA_PLUGINS", mfsrc::MF_SOURCE_READER_DISABLE_CAMERA_PLUGINS, 1},
            {"MF_SOURCE_READER_ENABLE_TRANSCODE_ONLY_TRANSFORMS", mfsrc::MF_SOURCE_READER_ENABLE_TRANSCODE_ONLY_TRANSFORMS, 1},
            {"MF_READWRITE_MMCSS_CLASS", mfsrc::MF_READWRITE_MMCSS_CLASS, 3},
            {"MF_READWRITE_MMCSS_PRIORITY", mfsrc::MF_READWRITE_MMCSS_PRIORITY, 1},
            {"MF_READWRITE_MMCSS_CLASS_AUDIO", mfsrc::MF_READWRITE_MMCSS_CLASS_AUDIO, 3},
            {"MF_READWRITE_MMCSS_PRIORITY_AUDIO", mfsrc::MF_READWRITE_MMCSS_PRIORITY_AUDIO, 1},
            {"MF_READWRITE_D3D_OPTIONAL", mfsrc::MF_READWRITE_D3D_OPTIONAL, 1},
            {"MF_READWRITE_ENABLE_AUTOFINALIZE", kReadWriteEnableAutofinalize, 1},
            {"MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN", mfsrc::MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN, 1},
            {"MF_SOURCE_READER_MEDIASOURCE_CONFIG (string)", mfsrc::MF_SOURCE_READER_MEDIASOURCE_CONFIG, 3},
        };
        for (const A& a : list) {
            MfAttributeStore::Item it;
            it.key = a.k;
            GuestAddr cfg = 0;
            if (a.kind == 1) {
                it.vt = kVtUi4;
                it.u32v = 1;
            } else if (a.kind == 3) {
                it.vt = kVtLpwstr;
                it.str = u"Audio";
            } else {
                cfg = attrs({u32_item(mfsrc::MF_SOURCE_READER_DISABLE_DXVA, 1)});
                it.vt = kVtUnknown;
                it.punk = cfg;
            }
            const GuestAddr at = attrs({it});
            if (cfg) (void)mgr.table().release(marshaler, cfg);
            u32 h = 0;
            const GuestAddr r = open_reader("av.mp4", at, &h);
            out.push_back(row(std::string("create with ") + a.n, h));
            if (r) {
                (void)rd_read(out, std::string(a.n) + " read", r, rs::kFirstAudio);
                release_reader(r);
            }
            (void)mgr.table().release(marshaler, at);
        }
    }

    /// "-- byte stream references": a guest byte stream (the probe's Pbs)
    /// whose references and Close the rows count.
    void byte_refs(Lines& out) {
        out.push_back("-- byte stream references");
        {
            auto st = make_fake_stream(mediatest::container("av.mp4").bytes);
            out.push_back(sfmt("probe stream ref before create=%u", fake_refs(st->cell)));
            GuestAddr r = 0;
            const u32 h = mf_source_reader_from_byte_stream(mgr, marshaler, st->cell, 0, r);
            out.push_back(row("MFCreateSourceReaderFromByteStream(probe stream)", h));
            out.push_back(sfmt("probe stream ref after create=%u closed=%d", fake_refs(st->cell), st->closed ? 1 : 0));
            if (r) {
                (void)rd_read(out, "probe stream read", r, rs::kFirstAudio);
                const GuestAddr pv = alloc(24);
                ASSERT_WRITE(memory.write_u16(pv, 20));  // VT_I8
                ASSERT_WRITE(memory.write_u64(pv + 8, 5000000));
                out.push_back(row("probe stream SetCurrentPosition(0.5 s)", rcall(r, rs::SetCurrentPosition, {put_guid(MfGuid{}), pv})));
                (void)rd_read(out, "probe stream read after seek", r, rs::kFirstAudio);
                (void)release(MfIface::SourceReaderEx, r);
            }
            // The probe sleeps 100 ms; Vitreo's release is synchronous, waited for boundedly.
            (void)eventually([&] { return fake_refs(st->cell) == 1 && st->closed; }, 500);
            out.push_back(sfmt("probe stream ref after release=%u closed=%d", fake_refs(st->cell), st->closed ? 1 : 0));
        }
        {
            auto st = make_fake_stream(mediatest::container("av.mp4").bytes);
            st->seekable = false;
            GuestAddr r = 0;
            const u32 h = mf_source_reader_from_byte_stream(mgr, marshaler, st->cell, 0, r);
            out.push_back(row("MFCreateSourceReaderFromByteStream(non-seekable)", h));
            out.push_back(sfmt("non-seekable ref after create=%u closed=%d", fake_refs(st->cell), st->closed ? 1 : 0));
            if (r) (void)release(MfIface::SourceReaderEx, r);
        }
        {
            auto st = make_fake_stream(mediatest::container("aac_lc48.aac").bytes);
            st->seekable = false;
            GuestAddr r = 0;
            const u32 h = mf_source_reader_from_byte_stream(mgr, marshaler, st->cell, 0, r);
            out.push_back(row("MFCreateSourceReaderFromByteStream(non-seekable ADTS)", h));
            if (r) {
                (void)rd_read(out, "non-seekable ADTS read", r, 0);
                const GuestAddr pv = alloc(24);
                ASSERT_WRITE(memory.write_u16(pv, 20));
                ASSERT_WRITE(memory.write_u64(pv + 8, 5000000));
                out.push_back(row("non-seekable ADTS SetCurrentPosition(0.5 s)", rcall(r, rs::SetCurrentPosition, {put_guid(MfGuid{}), pv})));
                (void)rd_read(out, "non-seekable ADTS read after seek", r, 0);
                (void)release(MfIface::SourceReaderEx, r);
            }
        }
    }

    // ---- mf_m5_fix_probe "== Fix AAC multi-frame" ------------------------------------------
    /// fix_outputs: ProcessOutput until it stops, one row per call.
    void fix_outputs(Lines& out, const std::string& tag, GuestAddr t, u32 cap, int& n, i64& total) {
        const u32 ps = is64 ? 8 : 4;
        for (int guard = 0; guard < 400; ++guard) {
            const GuestAddr so = out_ptr(), bo = out_ptr();
            EXPECT_EQ(mgr.samples().create(marshaler, so), S_OK_HR);
            const GuestAddr s = static_cast<GuestAddr>(rd_ptr(so));
            EXPECT_EQ(mgr.buffers().create_aligned(marshaler, cap, 0, bo), S_OK_HR);
            const GuestAddr b = static_cast<GuestAddr>(rd_ptr(bo));
            mgr.samples().find(s)->add_buffer(marshaler, b);
            (void)mgr.table().release(marshaler, b);
            const GuestAddr db = alloc(4 * ps), st = alloc(4);
            ASSERT_WRITE(memory.write_u32(db, 0));
            ASSERT_WRITE(is64 ? memory.write_u64(db + ps, s) : memory.write_u32(db + ps, s));
            ASSERT_WRITE(memory.write_u32(db + 2 * ps, 0));
            ASSERT_WRITE(is64 ? memory.write_u64(db + 3 * ps, 0) : memory.write_u32(db + 3 * ps, 0));
            const u32 h = hr(MfIface::Transform, t, 25, {0, 1, db, st});
            const u32 status = rd32(db + 2 * ps);
            if (h & 0x80000000u) {
                out.push_back(sfmt("%s out -> %08x status=0x%x", tag.c_str(), h, status));
                (void)mgr.table().release(marshaler, s);
                return;
            }
            auto o = mgr.samples().find(s);
            u32 len = 0;
            for (GuestAddr x : o->buffers()) {
                u32 cur = 0;
                (void)mgr.buffers().current_length_any(marshaler, x, cur);
                len += cur;
            }
            out.push_back(sfmt("%s out %d -> %08x status=0x%x time=%lld dur=%lld len=%u", tag.c_str(), n, h, status,
                               static_cast<long long>(o->sample_time().value_or(-1)),
                               static_cast<long long>(o->sample_duration().value_or(-1)), len));
            ++n;
            total += len;
            (void)mgr.table().release(marshaler, s);
        }
    }
    void fix_aac_run(Lines& out, const char* name, GuestAddr in_type, const MfGuid& sub, bool big,
                     const std::vector<GuestAddr>& ins) {
        const std::string tag = sfmt("AAC %s %s", name, big ? "1MiB" : "cbSize");
        const GuestAddr t = host_transform(mft::CLSID_MSAACDecMFT);
        ASSERT_NE(t, 0u);
        out.push_back(row(tag + " SetInputType", hr(MfIface::Transform, t, 15, {0, in_type, 0})));
        for (u32 i = 0; i < 32; ++i) {
            const GuestAddr po = out_ptr();
            if (hr(MfIface::Transform, t, 14, {0, i, po}) != 0) break;
            const GuestAddr o = static_cast<GuestAddr>(rd_ptr(po));
            if (mfconv::get_guid(items(o), mfguid::MF_MT_SUBTYPE) == sub) {
                const u32 h = hr(MfIface::Transform, t, 16, {0, o, 0});
                out.push_back(sfmt("%s SetOutputType(available %u) -> %08x %s", tag.c_str(), i, h, rd_type_text(o).c_str()));
                (void)mgr.table().release(marshaler, o);
                break;
            }
            (void)mgr.table().release(marshaler, o);
        }
        const GuestAddr osi = alloc(12);
        const u32 h = hr(MfIface::Transform, t, 7, {0, osi});
        const u32 cb = rd32(osi + 4);
        out.push_back(sfmt("%s GetOutputStreamInfo -> %08x flags=0x%x cbSize=%u align=%u", tag.c_str(), h, rd32(osi), cb,
                           rd32(osi + 8)));
        const u32 cap = big ? (1u << 20) : (cb ? cb : 1);
        (void)hr(MfIface::Transform, t, 23, {kMftMessageNotifyBeginStreaming, 0});
        (void)hr(MfIface::Transform, t, 23, {kMftMessageNotifyStartOfStream, 0});
        int n = 0;
        i64 total = 0;
        for (usize i = 0; i < ins.size(); ++i) {
            auto so = mgr.samples().find(ins[i]);
            u32 len = 0;
            for (GuestAddr x : so->buffers()) {
                u32 cur = 0;
                (void)mgr.buffers().current_length_any(marshaler, x, cur);
                len += cur;
            }
            const u32 ih = hr(MfIface::Transform, t, 24, {0, ins[i], 0});
            out.push_back(sfmt("%s in %zu (len=%u time=%lld dur=%lld) -> %08x", tag.c_str(), i, len,
                               static_cast<long long>(so->sample_time().value_or(-1)),
                               static_cast<long long>(so->sample_duration().value_or(-1)), ih));
            fix_outputs(out, tag, t, cap, n, total);
        }
        out.push_back(row(tag + " COMMAND_DRAIN", hr(MfIface::Transform, t, 23, {kMftMessageCommandDrain, 0})));
        fix_outputs(out, tag, t, cap, n, total);
        out.push_back(sfmt("%s: outputs=%d bytes=%lld", tag.c_str(), n, static_cast<long long>(total)));
        (void)mgr.table().release(marshaler, t);
    }
    /// fix_aac without its native-type key rows (the source's type, owned by
    /// the source replays).
    void fix_aac(Lines& out) {
        GuestAddr r = open_reader("aac_lc48.aac");
        ASSERT_NE(r, 0u);
        const GuestAddr po = out_ptr();
        ASSERT_EQ(rcall(r, rs::GetNativeMediaType, {0, 0, po}), 0u);
        const GuestAddr nt = static_cast<GuestAddr>(rd_ptr(po));
        std::vector<GuestAddr> ins;
        for (int k = 0; k < 16; ++k) {
            Read x = read(r, 0);
            if ((x.hr & 0x80000000u) || !x.sample) break;
            ins.push_back(x.sample);
        }
        out.push_back(sfmt("native samples=%zu", ins.size()));
        release_reader(r);
        fix_aac_run(out, "Float", nt, mfguid::MFAudioFormat_Float, false, ins);
        fix_aac_run(out, "Float", nt, mfguid::MFAudioFormat_Float, true, ins);
        fix_aac_run(out, "PCM", nt, mfguid::MFAudioFormat_PCM, false, ins);
        fix_aac_run(out, "PCM", nt, mfguid::MFAudioFormat_PCM, true, ins);
        for (GuestAddr s : ins) (void)mgr.table().release(marshaler, s);
        (void)mgr.table().release(marshaler, nt);
    }

    // ---- mf_m5_fix_probe "== Fix type keys" ------------------------------------------------
    static std::string key_name(const MfGuid& k) {
        using namespace mfguid;
        static const std::vector<std::pair<MfGuid, const char*>> n = {
            {MF_MT_MAJOR_TYPE, "MF_MT_MAJOR_TYPE"}, {MF_MT_SUBTYPE, "MF_MT_SUBTYPE"},
            {MF_MT_ALL_SAMPLES_INDEPENDENT, "MF_MT_ALL_SAMPLES_INDEPENDENT"},
            {MF_MT_FIXED_SIZE_SAMPLES, "MF_MT_FIXED_SIZE_SAMPLES"}, {MF_MT_SAMPLE_SIZE, "MF_MT_SAMPLE_SIZE"},
            {MF_MT_AUDIO_NUM_CHANNELS, "MF_MT_AUDIO_NUM_CHANNELS"},
            {MF_MT_AUDIO_SAMPLES_PER_SECOND, "MF_MT_AUDIO_SAMPLES_PER_SECOND"},
            {MF_MT_AUDIO_AVG_BYTES_PER_SECOND, "MF_MT_AUDIO_AVG_BYTES_PER_SECOND"},
            {MF_MT_AUDIO_BLOCK_ALIGNMENT, "MF_MT_AUDIO_BLOCK_ALIGNMENT"},
            {MF_MT_AUDIO_BITS_PER_SAMPLE, "MF_MT_AUDIO_BITS_PER_SAMPLE"},
            {MF_MT_AUDIO_CHANNEL_MASK, "MF_MT_AUDIO_CHANNEL_MASK"},
            {MF_MT_AUDIO_PREFER_WAVEFORMATEX, "MF_MT_AUDIO_PREFER_WAVEFORMATEX"},
            {MF_MT_FRAME_SIZE, "MF_MT_FRAME_SIZE"}, {MF_MT_FRAME_RATE, "MF_MT_FRAME_RATE"},
            {MF_MT_PIXEL_ASPECT_RATIO, "MF_MT_PIXEL_ASPECT_RATIO"}, {MF_MT_INTERLACE_MODE, "MF_MT_INTERLACE_MODE"},
            {MF_MT_DEFAULT_STRIDE, "MF_MT_DEFAULT_STRIDE"}, {MF_MT_AVG_BITRATE, "MF_MT_AVG_BITRATE"},
            {MF_MT_AVG_BIT_ERROR_RATE, "MF_MT_AVG_BIT_ERROR_RATE"},
            {MF_MT_GEOMETRIC_APERTURE, "MF_MT_GEOMETRIC_APERTURE"}, {MF_MT_PAN_SCAN_APERTURE, "MF_MT_PAN_SCAN_APERTURE"},
            {MF_MT_MINIMUM_DISPLAY_APERTURE, "MF_MT_MINIMUM_DISPLAY_APERTURE"},
            {MF_MT_VIDEO_NOMINAL_RANGE, "MF_MT_VIDEO_NOMINAL_RANGE"}, {mfguid::MF_MT_ORIGINAL_4CC, "MF_MT_ORIGINAL_4CC"},
            {mft::MF_MT_COMPRESSED, "MF_MT_COMPRESSED"}, {mfsrc::MF_MT_VIDEO_ROTATION, "MF_MT_VIDEO_ROTATION"},
        };
        for (const auto& [g, name] : n)
            if (g == k) return name;
        return source_guid_name(k, false);
    }
    /// dump_attrs of mf_probe_common.h over a type, one row per key (sorted:
    /// Windows' store order is not a contract).
    Lines key_rows(const std::string& prefix, GuestAddr t) {
        Lines out;
        const auto it = items(t);
        for (const auto& x : it) {
            std::string v;
            if (x.vt == kVtUi4) {
                if (x.key == mfguid::MF_MT_ORIGINAL_4CC) {
                    std::string c;
                    for (int i = 0; i < 4; ++i) c.push_back(static_cast<char>((x.u32v >> (8 * i)) & 0xFF));
                    v = "u32=fourcc:" + c;
                } else {
                    v = sfmt("u32=%u", x.u32v);
                }
            } else if (x.vt == kVtUi8) {
                v = sfmt("u64=%u,%u", static_cast<u32>(x.u64v >> 32), static_cast<u32>(x.u64v));
            } else if (x.vt == kVtClsid) {
                const std::string g = reader_guid_name(x.guid);
                v = "guid=" + (g[0] == '{' ? std::string("unnamed") : g);
            } else if (x.vt == kVtBlob) {
                v = sfmt("blob len=%zu", x.blob.size());
            } else {
                v = sfmt("vt=%u", x.vt);
            }
            out.push_back(sfmt("%s %s -> 00000000 %s", prefix.c_str(), key_name(x.key).c_str(), v.c_str()));
        }
        std::sort(out.begin(), out.end());
        out.insert(out.begin(), sfmt("%s count -> 00000000 %zu", prefix.c_str(), it.size()));
        return out;
    }
    /// The recorded dump for @p prefix, keys sorted.
    static Lines recorded_keys(const Lines& sec, const std::string& prefix) {
        Lines keys, head;
        for (const auto& l : sec) {
            if (l.rfind(prefix + " count -> ", 0) == 0) head.push_back(l);
            else if (l.rfind(prefix + " MF_", 0) == 0 || l.rfind(prefix + " {", 0) == 0) keys.push_back(l);
        }
        std::sort(keys.begin(), keys.end());
        head.insert(head.end(), keys.begin(), keys.end());
        return head;
    }
    void audio_keys(const Lines& sec, const std::string& file) {
        struct O { const char* name; MfGuid sub; u32 rate, ch, bits; };
        const O outs[] = {{"Float", mfguid::MFAudioFormat_Float, 0, 0, 0}, {"PCM", mfguid::MFAudioFormat_PCM, 0, 0, 0},
                          {"PCM 44100 mono 16", mfguid::MFAudioFormat_PCM, 44100, 1, 16},
                          {"Float 48000 stereo", mfguid::MFAudioFormat_Float, 48000, 2, 32},
                          {"PCM 22050 6ch", mfguid::MFAudioFormat_PCM, 22050, 6, 16}};
        for (const O& o : outs) {
            GuestAddr r = open_reader(file);
            ASSERT_NE(r, 0u);
            const GuestAddr want = pcm(o.sub, o.rate, o.ch, o.bits);
            EXPECT_EQ(rcall(r, rs::SetCurrentMediaType, {rs::kFirstAudio, 0, want}), 0u) << file << " " << o.name;
            (void)mgr.table().release(marshaler, want);
            const GuestAddr po = out_ptr();
            ASSERT_EQ(rcall(r, rs::GetCurrentMediaType, {rs::kFirstAudio, po}), 0u);
            const GuestAddr t = static_cast<GuestAddr>(rd_ptr(po));
            const std::string prefix = file + " " + o.name + " current";
            expect_section(key_rows(prefix, t), recorded_keys(sec, prefix), prefix);
            (void)mgr.table().release(marshaler, t);
            release_reader(r);
        }
    }
    void video_keys(const Lines& sec, const std::string& file) {
        GuestAddr r = open_reader(file);
        ASSERT_NE(r, 0u);
        ASSERT_EQ(set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mft::MFVideoFormat_NV12), 0u);
        for (int k = 0; k < 4; ++k) {
            Read x = read(r, rs::kFirstVideo);
            ASSERT_EQ(x.hr, 0u);
            if (k == 0) {
                auto so = mgr.samples().find(x.sample);
                ASSERT_TRUE(so && !so->buffers().empty());
                u32 cur = 0, mx = 0;
                (void)mgr.buffers().current_length_any(marshaler, so->buffers()[0], cur);
                (void)mgr.buffers().max_length_any(marshaler, so->buffers()[0], mx);
                const std::string row_b = sfmt("%s buffer 0 current=%u max=%u", file.c_str(), cur, mx);
                bool found = false;
                for (const auto& l : sec)
                    if (l.rfind(file + " buffer 0 ", 0) == 0) {
                        EXPECT_EQ(row_b, l);
                        found = true;
                    }
                EXPECT_TRUE(found) << row_b;
            }
            drop(x);
        }
        const GuestAddr po = out_ptr();
        ASSERT_EQ(rcall(r, rs::GetCurrentMediaType, {rs::kFirstVideo, po}), 0u);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(po));
        const std::string prefix = file + " NV12 current after reads";
        Lines got = key_rows(prefix, t), want = recorded_keys(sec, prefix);
        // frag.mp4: the source's MF_MT_AVG_BITRATE is an open row
        // (test_mf_media_source kOpenRows: 93528 recorded, not the fragments'
        // bytes over the mehd duration); the decoder copies whichever it has.
        if (file == "frag.mp4")
            for (Lines* v : {&got, &want})
                for (auto& l : *v)
                    if (l.rfind(prefix + " MF_MT_AVG_BITRATE ", 0) == 0) l = prefix + " MF_MT_AVG_BITRATE (open)";
        expect_section(got, want, prefix);
        (void)mgr.table().release(marshaler, t);
        release_reader(r);
    }

    /// The recorded section split at its "-- " titles.
    static std::map<std::string, Lines> chunks(const Lines& all) {
        std::map<std::string, Lines> m;
        std::string cur;
        for (const auto& l : all) {
            if (l.rfind("-- ", 0) == 0) cur = l;
            m[cur].push_back(l);
        }
        return m;
    }
    void expect_chunk(const Lines& got, const std::map<std::string, Lines>& want) {
        ASSERT_FALSE(got.empty());
        auto it = want.find(got.front());
        ASSERT_NE(it, want.end()) << got.front();
        expect_section(got, it->second, got.front());
    }

    // ---- reads through the Audio Resampler DSP (decision 9) ------------------------------------
    static i64 field(const std::string& l, const std::string& k) {
        const auto p = l.find(" " + k + "=");
        return p == std::string::npos ? -1 : std::stoll(l.substr(p + k.size() + 2));
    }
    static std::string flags_of(const std::string& l) {
        const auto p = l.find(" flags=");
        if (p == std::string::npos) return "";
        const auto e = l.find(' ', p + 7);
        return l.substr(p + 7, e == std::string::npos ? std::string::npos : e - p - 7);
    }
    /// Known deviation: the resampler's content and its leading
    /// frames are AudioToolbox's, so a rate-changing group of reads differs
    /// from Windows' by the head only. With H the first read's frame
    /// difference (the two filters' withheld lookahead, at most the in-box
    /// filter's 32 lower-rate frames): the same reads end the same way, each
    /// read's frames within H + 1, its time and duration within H + 1 frames,
    /// and the frames of all reads within 1 (the tail flushed at drain gives
    /// back what the head withheld, once read to the end). A group with H = 0 (no rate change)
    /// matches line for line.
    void expect_resampled(const Lines& got, const Lines& want, u32 rate, u32 block, const std::string& what) {
        ASSERT_EQ(got.size(), want.size()) << what;
        ASSERT_FALSE(want.empty()) << what;
        ASSERT_GT(rate, 0u) << what;
        ASSERT_GT(block, 0u) << what;
        const auto frames = [&](const std::string& l) { return std::max<i64>(field(l, "len"), 0) / block; };
        const i64 head = std::llabs(frames(got[0]) - frames(want[0]));
        EXPECT_LE(head, 32) << what << ": " << got[0] << " vs " << want[0];
        if (head == 0) {
            expect_section(got, want, what);
            return;
        }
        const i64 frame_hns = (10'000'000ll + rate - 1) / rate;
        i64 total_g = 0, total_w = 0;
        for (usize i = 0; i < want.size(); ++i) {
            const std::string& g = got[i];
            const std::string& w = want[i];
            EXPECT_EQ(g.substr(0, g.find(" -> ") + 12), w.substr(0, w.find(" -> ") + 12)) << what;  // tag and HRESULT
            EXPECT_EQ(flags_of(g), flags_of(w)) << g << " vs " << w;
            EXPECT_EQ(g.find("sample=null") == std::string::npos, w.find("sample=null") == std::string::npos) << g << " vs " << w;
            if (w.find("sample=null") != std::string::npos) continue;
            total_g += frames(g);
            total_w += frames(w);
            EXPECT_LE(std::llabs(frames(g) - frames(w)), head + 1) << g << " vs " << w;
            EXPECT_LE(std::llabs(field(g, "ts") - field(w, "ts")), (head + 1) * frame_hns) << g << " vs " << w;
            EXPECT_LE(std::llabs(field(g, "dur") - field(w, "dur")), (head + 1) * frame_hns) << g << " vs " << w;
            EXPECT_EQ(field(g, "bufs"), field(w, "bufs")) << g << " vs " << w;
        }
        // Read to the end of the stream, the totals agree; a group cut short
        // before the drain carries the head difference.
        const bool ended = want.back().find("ENDOFSTREAM") != std::string::npos || want.back().find("flags=0x2") != std::string::npos;
        EXPECT_LE(std::llabs(total_g - total_w), ended ? 1 : head + 1) << what << ": " << total_g << " vs " << total_w << " frames";
    }
    /// The output rate and block alignment of a recorded "<name> current -> ..." row.
    static std::pair<u32, u32> rate_block(const Lines& w, const std::string& name) {
        for (const auto& l : w)
            if (l.rfind(name + " current -> ", 0) == 0) return {static_cast<u32>(field(l, "rate")), static_cast<u32>(field(l, "block"))};
        return {0, 0};
    }
    /// The output rate and block alignment of reader r's current audio type.
    std::pair<u32, u32> current_rate_block(GuestAddr r) {
        const GuestAddr po = out_ptr();
        if (rcall(r, rs::GetCurrentMediaType, {rs::kFirstAudio, po}) != 0) return {0, 0};
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(po));
        const auto it = items(t);
        const std::pair<u32, u32> rb{mfconv::get_u32(it, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND).value_or(0),
                                     mfconv::get_u32(it, mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT).value_or(0)};
        (void)mgr.table().release(marshaler, t);
        return rb;
    }

    /// mf_m5_fix_probe fix_reader_buffers_one / mf_m5_fix3_probe fix3_one: per read
    /// "ts dur len max bufs" (the buffer letters of fix3 are left out: which
    /// buffer object a read reuses is the pool's, and the heap reuses freed
    /// addresses). hold = the previous sample is kept until the next read returns.
    struct BufferRows {
        Lines reads;
        std::vector<u32> max;
        u32 rate{0}, block{0};
        bool resampled{false};
    };
    BufferRows buffer_rows(const std::string& file, const std::string& tag, const MfGuid& sub, u32 rate, u32 ch, u32 bits,
                           int count, bool hold) {
        BufferRows b;
        const GuestAddr want = pcm(sub, rate, ch, bits);
        GuestAddr r = open_reader(file);
        EXPECT_NE(r, 0u) << file;
        if (!r) return b;
        b.reads.push_back(row(tag + " SetCurrentMediaType", rcall(r, rs::SetCurrentMediaType, {rs::kFirstAudio, 0, want})));
        (void)mgr.table().release(marshaler, want);
        std::tie(b.rate, b.block) = current_rate_block(r);
        b.resampled = transforms_row("x", r, rs::kFirstAudio, true).find("MFT_CATEGORY_AUDIO_EFFECT") != std::string::npos;
        Read held;
        for (int k = 0; k < count; ++k) {
            Read x = read(r, rs::kFirstAudio);
            drop(held);
            if ((x.hr & 0x80000000u) || !x.sample) {
                b.reads.push_back(sfmt("%s read %d -> %08x flags=0x%x", tag.c_str(), k, x.hr, x.flags));
                drop(x);
                break;
            }
            const GuestAddr du = alloc(8), len = alloc(4), bufs = alloc(4);
            i64 dur = 0;
            if (hr(MfIface::Sample, x.sample, 37, {du}) == 0) dur = static_cast<i64>(rd64(du));
            ASSERT_WRITE(memory.write_u32(len, 0));
            ASSERT_WRITE(memory.write_u32(bufs, 0));
            (void)hr(MfIface::Sample, x.sample, 45, {len});
            (void)hr(MfIface::Sample, x.sample, 39, {bufs});
            u32 mx = 0;
            if (auto so = mgr.samples().find(x.sample); so && !so->buffers().empty())
                (void)mgr.buffers().max_length_any(marshaler, so->buffers()[0], mx);
            b.reads.push_back(sfmt("%s read %d -> %08x flags=%x ts=%lld dur=%lld len=%u bufs=%u", tag.c_str(), k, x.hr, x.flags,
                                   static_cast<long long>(x.ts), static_cast<long long>(dur), rd32(len), rd32(bufs)));
            b.max.push_back(mx);
            if (hold) held = x;
            else drop(x);
        }
        drop(held);
        release_reader(r);
        return b;
    }
    /// A recorded fix / fix3 group in the same notation: the "max=" values
    /// apart, the letters dropped, "flags=0" on every sample row.
    static BufferRows recorded_buffer_rows(const Lines& sec, const std::string& tag) {
        BufferRows b;
        for (const auto& l : sec) {
            if (l.rfind(tag + " ", 0) != 0) continue;
            const std::string rest = l.substr(tag.size() + 1);
            if (rest.rfind("SetCurrentMediaType", 0) == 0) {
                b.reads.push_back(l);
                continue;
            }
            if (rest.rfind("read ", 0) != 0) continue;
            if (l.find(" max=") == std::string::npos) {
                b.reads.push_back(l);
                continue;
            }
            b.max.push_back(static_cast<u32>(field(l, "max")));
            b.reads.push_back(sfmt("%s flags=0 ts=%lld dur=%lld len=%lld bufs=%lld", l.substr(0, l.find(" ts=")).c_str(),
                                   static_cast<long long>(field(l, "ts")), static_cast<long long>(field(l, "dur")),
                                   static_cast<long long>(field(l, "len")), static_cast<long long>(field(l, "bufs"))));
        }
        return b;
    }
    /// Replays one group: SetCurrentMediaType exactly, the reads exactly or
    /// (through a rate-changing resampler) by decision 9, and each read's buffer
    /// max length exactly except the reads named in pool (the in-box reader's
    /// sample pool hands those a buffer sized for another input).
    void expect_buffer_rows(const BufferRows& got, const BufferRows& want, const std::string& what, const std::set<usize>& pool) {
        ASSERT_FALSE(want.reads.empty()) << what << ": not recorded";
        ASSERT_EQ(got.reads.size(), want.reads.size()) << what;
        EXPECT_EQ(got.reads.front(), want.reads.front()) << what;
        const Lines g(got.reads.begin() + 1, got.reads.end()), w(want.reads.begin() + 1, want.reads.end());
        if (got.resampled) expect_resampled(g, w, got.rate, got.block, what);
        else expect_section(g, w, what);
        ASSERT_EQ(got.max.size(), want.max.size()) << what;
        for (usize i = 0; i < want.max.size(); ++i) {
            if (pool.count(i)) {
                EXPECT_NE(got.max[i], want.max[i]) << what << " read " << i << ": a pool row that now matches";
                EXPECT_GE(got.max[i], static_cast<u32>(field(g[i], "len"))) << what << " read " << i;
            } else {
                EXPECT_EQ(got.max[i], want.max[i]) << what << " read " << i;
            }
        }
    }
};

// "-- <audio file>" chunks: native types and reads, decoder-only reads (the
// AAC decoder's multi-frame packing in the reader's buffer), converted current
// types and transform lists line by line; the reads through the Audio
// Resampler DSP (a "<format> transforms:" row listing MFT_CATEGORY_AUDIO_EFFECT)
// line by line without a rate change and by decision 9 with one
// (expect_resampled: AudioToolbox's leading frames).
TEST_P(MfReaderMore, AudioFileRowsReplay) {
    const auto want = chunks(rec("mf_m5_source_probe").section("Reader more"));
    for (const char* f : {"aac_lc48.aac", "mp3_44s.mp3", "pcm16.wav", "ext51.wav", "frag.mp4", "hevc.mp4"}) {
        Lines got;
        reader_file(got, f);
        ASSERT_FALSE(got.empty());
        const Lines& w = want.at(got.front());
        std::vector<std::string> converted;
        for (const auto& l : w) {
            const auto p = l.find(" transforms: count=");
            if (p != std::string::npos && l.find("MFT_CATEGORY_AUDIO_EFFECT", p) != std::string::npos)
                converted.push_back(l.substr(0, p));
        }
        const auto group = [&](const std::string& l) -> int {
            for (usize i = 0; i < converted.size(); ++i)
                if (l.rfind(converted[i] + " read ", 0) == 0) return static_cast<int>(i);
            return -1;
        };
        Lines g2, w2;
        std::vector<Lines> gr(converted.size()), wr(converted.size());
        for (const auto& l : got)
            if (const int i = group(l); i < 0) g2.push_back(l);
            else gr[i].push_back(l);
        for (const auto& l : w)
            if (const int i = group(l); i < 0) w2.push_back(l);
            else wr[i].push_back(l);
        expect_section(g2, w2, got.front());
        for (usize i = 0; i < converted.size(); ++i) {
            const auto [rate, block] = rate_block(w, converted[i]);
            expect_resampled(gr[i], wr[i], rate, block, got.front() + " " + converted[i]);
        }
    }
}

// mf_m5_fix_probe "== Fix reader buffers" and mf_m5_fix3_probe "== Fix3
// resampler buffers": the reader's output buffers. A decoder's are
// MFCreateMediaBufferFromMediaType's for its output type and the duration of
// the first input (AacMultiFrameRowsReplay); the Audio Resampler DSP's for its
// output type and the longest input so far (aac_lc48.aac PCM 44100 mono 16:
// 77154 = the 8746653 hns first input's, a.m4a 1890 for 213333 hns, mp3_44s.mp3
// Float 48000 190600 for the longer second input). Deviation: Windows' reader
// recycles buffers through a sample pool and hands aac_lc48.aac read 2 a fresh
// one sized for that read's own shorter input (26354 for 2986662 hns), and the
// mp3 tail after drain one sized for the last input (20072) or, holding the
// previous sample, the first buffer (186008); Vitreo's is the longest input's
// in every read.
TEST_P(MfReaderMore, ResamplerBufferRowsReplay) {
    struct Cfg {
        const char* file;
        const char* name;
        MfGuid sub;
        u32 rate, ch, bits;
        std::set<usize> pool;
    };
    const auto F = mfguid::MFAudioFormat_Float, P = mfguid::MFAudioFormat_PCM;
    const std::vector<Cfg> fix = {
        {"aac_lc48.aac", "Float", F, 0, 0, 0, {}},
        {"aac_lc48.aac", "PCM", P, 0, 0, 0, {}},
        {"aac_lc48.aac", "PCM 44100 mono 16", P, 44100, 1, 16, {2}},
        {"mp3_44s.mp3", "Float", F, 0, 0, 0, {}},
        {"pcm16.wav", "Float", F, 0, 0, 0, {}},
        {"a.m4a", "Float", F, 0, 0, 0, {}},
        {"a.m4a", "PCM 44100 mono 16", P, 44100, 1, 16, {}},
    };
    const auto sec = rec("mf_m5_fix_probe").section("Fix reader buffers");
    for (const auto& c : fix) {
        const std::string tag = std::string(c.file) + " " + c.name;
        expect_buffer_rows(buffer_rows(c.file, tag, c.sub, c.rate, c.ch, c.bits, 6, false), recorded_buffer_rows(sec, tag), tag,
                           c.pool);
    }
    const std::vector<Cfg> fix3 = {
        {"aac_lc48.aac", "PCM 44100 mono 16", P, 44100, 1, 16, {2}},
        {"aac_lc48.aac", "Float 44100 2ch", F, 44100, 2, 32, {2}},
        {"a.m4a", "PCM 44100 mono 16", P, 44100, 1, 16, {}},
        {"mp3_44s.mp3", "Float 48000", F, 48000, 0, 0, {3}},
        {"pcm16.wav", "Float", F, 0, 0, 0, {}},
        {"pcm16.wav", "Float 48000", F, 48000, 0, 0, {}},
    };
    const auto sec3 = rec("mf_m5_fix3_probe").section("Fix3 resampler buffers");
    for (const char* mode : {"plain", "sleep", "hold"})
        for (const auto& c : fix3) {
            const std::string tag = std::string(c.file) + " " + c.name + " " + mode;
            expect_buffer_rows(buffer_rows(c.file, tag, c.sub, c.rate, c.ch, c.bits, 8, std::string(mode) == "hold"),
                               recorded_buffer_rows(sec3, tag), tag, c.pool);
        }
}

TEST_P(MfReaderMore, VideoFileRowsReplay) {
    const auto want = chunks(rec("mf_m5_source_probe").section("Reader more"));
    for (const char* f : {"frag.mp4", "hevc.mp4", "avc3.mp4"}) {
        Lines got;
        reader_video_file(got, f);
        expect_chunk(got, want);
    }
}

// "-- gap.mp4 ticks". Deviation (the source's gap.mp4 row of MfMediaSourceTest):
// Windows delivers audio media sample 30 twice ("#30 time=6400000 dur=10" at the
// end of the first edit segment, then in the second), Vitreo once, so the
// reader's audio reads are one fewer (62 recorded with the end-of-stream read);
// no stream tick either way.
TEST_P(MfReaderMore, GapTickRowsReplay) {
    const auto want = chunks(rec("mf_m5_source_probe").section("Reader more"));
    Lines b;
    gap_ticks(b);
    ASSERT_EQ(want.at("-- gap.mp4 ticks"), (Lines{"-- gap.mp4 ticks", "gap audio reads=62 ticks=0"}));
    EXPECT_EQ(b, (Lines{"-- gap.mp4 ticks", "gap audio reads=61 ticks=0"}));
}

TEST_P(MfReaderMore, SelectionAndDrainRowsReplay) {
    const auto want = chunks(rec("mf_m5_source_probe").section("Reader more"));
    Lines a, c;
    selection(a);
    expect_chunk(a, want);
    drain(c);
    expect_chunk(c, want);
}

TEST_P(MfReaderMore, PresentationAttributeRowsReplay) {
    const auto want = chunks(rec("mf_m5_source_probe").section("Reader more"));
    Lines got;
    presentation(got);
    expect_chunk(got, want);
}

TEST_P(MfReaderMore, ServicesAndTransformRowsReplay) {
    const auto want = chunks(rec("mf_m5_source_probe").section("Reader more"));
    Lines got;
    m4a(got);
    expect_chunk(got, want);
}

// mf_m5_fix_probe "== Fix AAC multi-frame": the AAC decoder fed the ADTS
// source's 46- and 14-frame samples packs released frames while a cbSize
// (49152 bytes) of its buffer is free: one frame per 49152-byte buffer
// (INCOMPLETE while frames remain), all released frames in 1 MiB; times run
// on from the first input's by the outputs' durations, which sum their
// frames' own (45 x 213333).
TEST_P(MfReaderMore, AacMultiFrameRowsReplay) {
    auto want = rec("mf_m5_fix_probe").section("Fix AAC multi-frame");
    Lines w;
    for (const auto& l : want)
        if (l.rfind("reader", 0) != 0 && l.rfind("native ", 0) != 0) w.push_back(l);
    w.insert(w.begin(), "native samples=2");
    Lines got;
    fix_aac(got);
    expect_section(got, w, "Fix AAC multi-frame");
}

// mf_m5_fix_probe "== Fix type keys": every key of the reader's converted
// audio types and its decoded NV12 types after four reads, and the decoded
// sample's buffer (MFCreateMediaBufferFromMediaType's 2D buffer: 41472 bytes
// for 176x144 NV12, pitch 192).
TEST_P(MfReaderMore, TypeKeyRowsReplay) {
    const auto sec = rec("mf_m5_fix_probe").section("Fix type keys");
    for (const char* f : {"aac_lc48.aac", "pcm16.wav", "ext51.wav", "mp3_44s.mp3"}) audio_keys(sec, f);
    for (const char* f : {"av.mp4", "frag.mp4", "avc3.mp4", "hevc.mp4"}) video_keys(sec, f);
}

// "-- byte stream references": the reader over a guest byte stream reads,
// seeks, closes the stream and drops every reference it took on release; a
// non-seekable stream without a URL or content type is refused
// (MF_E_UNSUPPORTED_BYTESTREAM_TYPE) and closed.
//
// Deviation: while the reader lives Windows holds two references on the
// stream ("probe stream ref after create=3"; mf_m5_fix_probe: 3 for MPEG-4,
// ADTS and WAVE, 4 for MP3), Vitreo one (its source's). Learn documents no
// count; the balance on release ("ref after release=1 closed=1") is replayed.
TEST_P(MfReaderMore, ByteStreamReferenceRowsReplay) {
    const auto all = chunks(rec("mf_m5_source_probe").section("Reader more"));
    Lines got;
    byte_refs(got);
    ASSERT_FALSE(got.empty());
    Lines want = all.at(got.front());
    ASSERT_EQ(got.size(), want.size());
    const std::string held = "probe stream ref after create=";
    for (usize i = 0; i < want.size(); ++i) {
        if (want[i].rfind(held, 0) != 0) continue;
        EXPECT_EQ(want[i], held + "3 closed=0");
        EXPECT_EQ(got[i], held + "2 closed=0");
        got[i] = want[i];
    }
    expect_section(got, want, got.front());
}

TEST_P(MfReaderMore, CreationAttributeRowsReplay) {
    const auto want = chunks(rec("mf_m5_source_probe").section("Reader more"));
    Lines got;
    creation(got);
    expect_chunk(got, want);
}

// mf_m5_fix2_probe "== Fix2 intermediate": per requested audio format, the
// reader's chain (each transform's current input and output: subtype, rate,
// channels, bits, MF_MT_AUDIO_CHANNEL_MASK, MF_MT_AUDIO_PREFER_WAVEFORMATEX,
// key count) and its current type. The intermediate before the Audio
// Resampler DSP is the decoder's first output (Float for MP3 and AAC).
// mf_m5_fix_probe "== Fix decoder keys" and mf_m5_fix2_probe "== Fix2 decoder
// streaming": the H.264 / HEVC decoder MFTs driven directly with the MPEG-4
// source's native type and samples (no drain): the NV12 output type before,
// at a stream change and after the first output, the output stream info, and
// every ProcessInput / ProcessOutput result. Key dumps compare as sets (the
// probe prints them in attribute-store order).
class MfReaderDecoderStreaming : public MfReaderMore {
protected:
    void run(const std::string& file, const MfGuid& clsid, const std::string& name) {
        const Lines fix = rec("mf_m5_fix_probe").section("Fix decoder keys");
        const Lines fix2 = rec("mf_m5_fix2_probe").section("Fix2 decoder streaming");
        const u32 ps = is64 ? 8 : 4;
        GuestAddr r = open_reader(file);
        ASSERT_NE(r, 0u);
        const GuestAddr pn = out_ptr();
        ASSERT_EQ(rcall(r, rs::GetNativeMediaType, {rs::kFirstVideo, 0, pn}), 0u);
        const GuestAddr nt = static_cast<GuestAddr>(rd_ptr(pn));
        // The HEVC decoder is Vitreo's packaged entry (Windows' is the
        // HEVC Video Extensions' MFT; the probe took MFTEnumEx's first).
        GuestAddr t = 0;
        if (clsid == MfGuid{}) {
            const GuestAddr out = out_ptr();
            auto f = mgr.transforms().packaged_host(u"Vitreo HEVC Video Decoder MFT");
            if (f && (*f)(marshaler, mft::IID_IMFTransform, out) == 0) t = static_cast<GuestAddr>(rd_ptr(out));
        } else {
            t = host_transform(clsid);
        }
        ASSERT_NE(t, 0u);
        Lines rows;  // the streaming rows, in order
        std::vector<std::pair<std::string, Lines>> dumps;
        const auto dump = [&](const std::string& prefix) {
            const GuestAddr po = out_ptr();
            if (hr(MfIface::Transform, t, 18, {0, po}) != 0) return;
            const GuestAddr c = static_cast<GuestAddr>(rd_ptr(po));
            dumps.emplace_back(prefix, key_rows(prefix, c));
            (void)mgr.table().release(marshaler, c);
        };
        const auto set_nv12 = [&] {
            for (u32 i = 0; i < 32; ++i) {
                const GuestAddr po = out_ptr();
                if (hr(MfIface::Transform, t, 14, {0, i, po}) != 0) break;
                const GuestAddr o = static_cast<GuestAddr>(rd_ptr(po));
                const bool nv12 = mfconv::get_guid(items(o), mfguid::MF_MT_SUBTYPE) == mft::MFVideoFormat_NV12;
                if (nv12) rows.push_back(sfmt("%s SetOutputType(NV12 %u) -> %08x", name.c_str(), i, hr(MfIface::Transform, t, 16, {0, o, 0})));
                (void)mgr.table().release(marshaler, o);
                if (nv12) return;
            }
        };
        rows.push_back(row(name + " SetInputType(native)", hr(MfIface::Transform, t, 15, {0, nt, 0})));
        set_nv12();
        dump(name + " current before output");
        const GuestAddr osi = alloc(12);
        u32 h = hr(MfIface::Transform, t, 7, {0, osi});
        rows.push_back(sfmt("%s GetOutputStreamInfo -> %08x flags=0x%x cbSize=%u align=%u", name.c_str(), h, rd32(osi),
                            rd32(osi + 4), rd32(osi + 8)));
        rows.push_back(row(name + " BEGIN_STREAMING", hr(MfIface::Transform, t, 23, {kMftMessageNotifyBeginStreaming, 0})));
        rows.push_back(row(name + " START_OF_STREAM", hr(MfIface::Transform, t, 23, {kMftMessageNotifyStartOfStream, 0})));
        int outs = 0;
        for (int k = 0; k < 40 && outs == 0; ++k) {
            Read x = read(r, rs::kFirstVideo);
            if ((x.hr & 0x80000000u) || !x.sample) {
                rows.push_back(sfmt("%s read %d -> %08x flags=0x%x", name.c_str(), k, x.hr, x.flags));
                drop(x);
                break;
            }
            rows.push_back(sfmt("%s ProcessInput %d -> %08x", name.c_str(), k, hr(MfIface::Transform, t, 24, {0, x.sample, 0})));
            drop(x);
            for (int guard = 0; guard < 8; ++guard) {
                ASSERT_EQ(hr(MfIface::Transform, t, 7, {0, osi}), 0u);
                GuestAddr s = 0;
                if (!(rd32(osi) & 0x300u)) {  // neither PROVIDES nor CAN_PROVIDE_SAMPLES
                    const GuestAddr so = out_ptr(), bo = out_ptr();
                    EXPECT_EQ(mgr.samples().create(marshaler, so), S_OK_HR);
                    s = static_cast<GuestAddr>(rd_ptr(so));
                    EXPECT_EQ(mgr.buffers().create_aligned(marshaler, std::max(rd32(osi + 4), 1u), 0, bo), S_OK_HR);
                    const GuestAddr b = static_cast<GuestAddr>(rd_ptr(bo));
                    mgr.samples().find(s)->add_buffer(marshaler, b);
                    (void)mgr.table().release(marshaler, b);
                }
                const GuestAddr db = alloc(4 * ps), st = alloc(4);
                ASSERT_WRITE(memory.write_u32(db, 0));
                ASSERT_WRITE(is64 ? memory.write_u64(db + ps, s) : memory.write_u32(db + ps, s));
                ASSERT_WRITE(memory.write_u32(db + 2 * ps, 0));
                ASSERT_WRITE(is64 ? memory.write_u64(db + 3 * ps, 0) : memory.write_u32(db + 3 * ps, 0));
                h = hr(MfIface::Transform, t, 25, {0, 1, db, st});
                const GuestAddr got_s = static_cast<GuestAddr>(is64 ? rd64(db + ps) : rd32(db + ps));
                if (h != mfsrc::kMfETransformNeedMoreInput || guard)
                    rows.push_back(sfmt("%s ProcessOutput %d.%d -> %08x status=0x%x", name.c_str(), k, guard, h, rd32(db + 2 * ps)));
                if (got_s && got_s != s) (void)mgr.runtime().release(marshaler, got_s);
                if (s) (void)mgr.table().release(marshaler, s);
                if (h == mfsrc::kMfETransformStreamChange) {
                    const GuestAddr po = out_ptr();
                    if (hr(MfIface::Transform, t, 18, {0, po}) == 0) {
                        const GuestAddr c = static_cast<GuestAddr>(rd_ptr(po));
                        rows.push_back(name + " current at stream change: " + rd_type_text(c));
                        (void)mgr.table().release(marshaler, c);
                    }
                    set_nv12();
                    dump(name + " current after stream change");
                    continue;
                }
                if (h & 0x80000000u) break;
                ++outs;
                break;
            }
        }
        rows.push_back(sfmt("%s outputs=%d faults=0", name.c_str(), outs));
        dump(name + " current after output");
        (void)mgr.table().release(marshaler, t);
        (void)mgr.table().release(marshaler, nt);
        release_reader(r);

        // How many inputs the decoder takes before its first output is the
        // in-box decoders' worker-thread timing (64- and 32-bit differ:
        // "HEVC ProcessOutput 11.0" vs "7.0"; the H.264 decoder gave none in
        // 24 inputs without a drain, where mf_m3_decoder_probe's feeds output
        // every frame): the input indexes and the "read"/"outputs" rows are
        // left out, the H.264 rows from the first ProcessInput on with them
        // (its stream change and decoded type are mf_m3_decoder_probe's
        // "== Stream change details"). The rest replays in order.
        const auto normal = [&](const Lines& in) {
            Lines out;
            for (const auto& l : in) {
                const std::string body = l.substr(name.size() + 1);
                if (body.rfind("ProcessInput ", 0) == 0 || body.rfind("read ", 0) == 0 || body.rfind("outputs=", 0) == 0)
                    continue;
                if (body.rfind("ProcessOutput ", 0) == 0) {
                    out.push_back(name + " ProcessOutput" + body.substr(body.find(" -> ")));
                    continue;
                }
                out.push_back(l);
            }
            return out;
        };
        const bool h264 = name == "H264";
        Lines want, got_rows = normal(rows);
        for (const auto& l : fix2)
            if (l.rfind(name + " ", 0) == 0 && l.find(" current after ") == std::string::npos) want.push_back(l);
        want = normal(want);
        if (h264) {
            const auto cut = [](Lines& v) {
                for (usize i = 0; i < v.size(); ++i)
                    if (v[i].find("START_OF_STREAM") != std::string::npos) {
                        v.resize(i + 1);
                        return;
                    }
            };
            cut(want);
            cut(got_rows);
        }
        expect_section(got_rows, want, name + " streaming");
        for (const auto& [prefix, got] : dumps) {
            const bool before = prefix.find("before output") != std::string::npos;
            if (h264 && !before) continue;
            expect_section(got, recorded_keys(before ? fix : fix2, prefix), prefix);
        }
    }
};

TEST_P(MfReaderDecoderStreaming, H264RowsReplay) { run("av.mp4", mft::CLSID_CMSH264DecoderMFT, "H264"); }
TEST_P(MfReaderDecoderStreaming, HevcRowsReplay) { run("hevc.mp4", MfGuid{}, "HEVC"); }
INSTANTIATE_TEST_SUITE_P(, MfReaderDecoderStreaming, ::testing::Bool(), bits_name);

class MfReaderIntermediate : public MfReaderMore {
protected:
    void replay(const std::string& file);
};

void MfReaderIntermediate::replay(const std::string& file) {
    Lines rows;
    for (const auto& l : rec("mf_m5_fix2_probe").section("Fix2 intermediate"))
        if (l.rfind(file + " ", 0) == 0) rows.push_back(l);
    ASSERT_FALSE(rows.empty()) << file;
    const auto audio_text = [&](GuestAddr t) -> std::string {
        if (!t) return "null";
        const auto it = items(t);
        auto u = [&](const MfGuid& k) { return mfconv::get_u32(it, k).value_or(0); };
        const auto opt = [&](const MfGuid& k) {
            const auto v = mfconv::get_u32(it, k);
            return v ? sfmt("%u", *v) : std::string("-");
        };
        return sfmt("%s rate=%u ch=%u bits=%u mask=%s prefer=%s attrs=%u",
                    reader_guid_name(mfconv::get_guid(it, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{})).c_str(),
                    u(mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND), u(mfguid::MF_MT_AUDIO_NUM_CHANNELS),
                    u(mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE), opt(mfguid::MF_MT_AUDIO_CHANNEL_MASK).c_str(),
                    opt(mfguid::MF_MT_AUDIO_PREFER_WAVEFORMATEX).c_str(), static_cast<u32>(it.size()));
    };
    struct Req {
        const char* name;
        MfGuid sub;
        u32 rate, ch, bits;
    };
    const auto P = mfguid::MFAudioFormat_PCM, F = mfguid::MFAudioFormat_Float;
    const Req reqs[] = {{"PCM", P, 0, 0, 0},
                        {"PCM 22050 2ch 16", P, 22050, 2, 16},
                        {"PCM 48000 2ch 16", P, 48000, 2, 16},
                        {"PCM 44100 2ch 16", P, 44100, 2, 16},
                        {"PCM 44100 6ch 16", P, 44100, 6, 16},
                        {"PCM 48000 6ch 16", P, 48000, 6, 16},
                        {"PCM 22050 6ch 16", P, 22050, 6, 16},
                        {"PCM 22050 1ch 16", P, 22050, 1, 16},
                        {"PCM 32000 1ch 16", P, 32000, 1, 16},
                        {"PCM 0 6ch 16", P, 0, 6, 16},
                        {"PCM 0 1ch 16", P, 0, 1, 16},
                        {"PCM 22050 0ch 16", P, 22050, 0, 16},
                        {"PCM 0 0ch 24", P, 0, 0, 24},
                        {"PCM 0 0ch 8", P, 0, 0, 8},
                        {"PCM 22050 2ch 8", P, 22050, 2, 8},
                        {"PCM 22050 6ch 24", P, 22050, 6, 24},
                        {"Float 22050 2ch", F, 22050, 2, 32},
                        {"Float 22050 6ch", F, 22050, 6, 32},
                        {"Float 0 6ch", F, 0, 6, 32},
                        {"Float 0 1ch", F, 0, 1, 32}};
    Lines got;
    {
        for (const Req& q : reqs) {
            const std::string tag = file + " " + q.name;
            GuestAddr r = open_reader(file);
            ASSERT_NE(r, 0u) << file;
            const GuestAddr want = pcm(q.sub, q.rate, q.ch, q.bits);
            const u32 h = rcall(r, rs::SetCurrentMediaType, {rs::kFirstAudio, 0, want});
            (void)mgr.table().release(marshaler, want);
            got.push_back(row(tag + " SetCurrentMediaType", h));
            if (h == 0) {
                u32 i = 0;
                for (; i < 4; ++i) {
                    const GuestAddr pcat = alloc(16), pt = out_ptr();
                    if (rcall(r, rs::GetTransformForStream, {rs::kFirstAudio, i, pcat, pt}) != 0) break;
                    MfGuid cat{};
                    (void)MfAttributeStore::read_guid(marshaler, pcat, cat);
                    const GuestAddr t = static_cast<GuestAddr>(rd_ptr(pt));
                    GuestAddr types[2] = {0, 0};
                    for (u32 k = 0; k < 2; ++k) {
                        const GuestAddr po = out_ptr();
                        if (mgr.runtime().call(marshaler, t, 17 + k, std::vector<u64>{t, 0, po}.data(), 3) == 0)
                            types[k] = static_cast<GuestAddr>(rd_ptr(po));
                    }
                    got.push_back(sfmt("%s transform %u %s in: %s", tag.c_str(), i, reader_guid_name(cat).c_str(),
                                       audio_text(types[0]).c_str()));
                    got.push_back(sfmt("%s transform %u %s out: %s", tag.c_str(), i, reader_guid_name(cat).c_str(),
                                       audio_text(types[1]).c_str()));
                    for (GuestAddr x : types)
                        if (x) (void)mgr.runtime().release(marshaler, x);
                    (void)mgr.runtime().release(marshaler, t);
                }
                got.push_back(sfmt("%s transforms=%u", tag.c_str(), i));
            }
            const GuestAddr po = out_ptr();
            if (rcall(r, rs::GetCurrentMediaType, {rs::kFirstAudio, po}) == 0) {
                const GuestAddr t = static_cast<GuestAddr>(rd_ptr(po));
                got.push_back(tag + " current: " + audio_text(t));
                (void)mgr.table().release(marshaler, t);
            }
            release_reader(r);
        }
    }
    expect_section(got, rows, "Fix2 intermediate " + file);
}

// Twenty readers per test (the fixture's guest thread stacks are not reused).
TEST_P(MfReaderIntermediate, Mp3RowsReplay) { replay("mp3_44s.mp3"); }
TEST_P(MfReaderIntermediate, AdtsRowsReplay) { replay("aac_lc48.aac"); }
TEST_P(MfReaderIntermediate, M4aRowsReplay) { replay("a.m4a"); }
TEST_P(MfReaderIntermediate, Wave51RowsReplay) { replay("ext51.wav"); }
TEST_P(MfReaderIntermediate, Pcm16RowsReplay) { replay("pcm16.wav"); }
INSTANTIATE_TEST_SUITE_P(, MfReaderIntermediate, ::testing::Bool(), bits_name);

INSTANTIATE_TEST_SUITE_P(, MfReaderMore, ::testing::Bool(), bits_name);

}  // namespace
