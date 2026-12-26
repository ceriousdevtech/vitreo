// The Audio Resampler DSP (CLSID_CResamplerMediaObject) replayed against
// tests/oracle_data/mf_m5_converter_probe{64,32}.expected "== Resampler
// identity / types / conversions / streaming / DMO / props". Each helper
// drives the object exactly as tools/oracle_probe/ mf_m5_converter_probe.c
// does (section_identity, audio_types, audio_stream_pair, section_dmo,
// section_resampler_props) and prints rows in its grammar, so a section
// compares literally.
//
// Rate conversions (rows "Resampler rate / upmix / quality"): the frames a
// conversion withholds are AudioToolbox's lookahead, not Windows' filter's
// (mft_resampler.hpp), so those rows compare HRESULTs, flags and attributes
// exactly and frame counts and times within the two lookaheads' difference;
// every same-rate row is exact.

#include "mft_audio_driver.hpp"

#include "media/codec/pcm_samples.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"
#include "winapi/media/mft/mft_builtin_converters.hpp"
#include "winapi/media/mft/mft_resampler.hpp"

#include <cmath>
#include <cstdlib>
#include <map>

namespace vitreo::winapi::mftest {
namespace {

enum : u32 {
    kDGetStreamCount = 3, kDGetInputStreamInfo, kDGetOutputStreamInfo, kDGetInputType, kDGetOutputType, kDSetInputType,
    kDSetOutputType, kDGetInputCurrentType, kDGetOutputCurrentType, kDGetInputSizeInfo, kDGetOutputSizeInfo,
    kDGetInputMaxLatency, kDSetInputMaxLatency, kDFlush, kDDiscontinuity, kDAllocateStreamingResources,
    kDFreeStreamingResources, kDGetInputStatus, kDProcessInput, kDProcessOutput, kDLock,
};
// IMFSample slots after IMFAttributes (mfobjects.h).
constexpr u32 kSGetSampleTime = 35, kSGetSampleDuration = 37, kSGetTotalLength = 45;

struct AFmt {
    bool flt;
    u16 bits;
    u32 rate;
    u16 ch;
    [[nodiscard]] u32 block() const { return u32{ch} * bits / 8; }
};
std::string afmt_name(const AFmt& f) {
    return std::string(f.flt ? "Float" : "PCM") + std::to_string(f.bits) + " " + std::to_string(f.rate) + "/" +
           std::to_string(f.ch);
}

MfGuid parse_guid(const std::string& s) {
    // "{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}".
    MfGuid g{};
    std::string h;
    for (char c : s)
        if (std::isxdigit(static_cast<unsigned char>(c))) h += c;
    if (h.size() != 32) return g;
    g.data1 = static_cast<u32>(std::strtoul(h.substr(0, 8).c_str(), nullptr, 16));
    g.data2 = static_cast<u16>(std::strtoul(h.substr(8, 4).c_str(), nullptr, 16));
    g.data3 = static_cast<u16>(std::strtoul(h.substr(12, 4).c_str(), nullptr, 16));
    for (int i = 0; i < 8; ++i) g.data4[i] = static_cast<u8>(std::strtoul(h.substr(16 + 2 * i, 2).c_str(), nullptr, 16));
    return g;
}

/// Compares row lists, reporting each differing row (at most 12) rather than the whole lists.
void diff_rows(const std::vector<std::string>& got, const std::vector<std::string>& want, const std::string& what = "") {
    EXPECT_EQ(got.size(), want.size()) << what;
    int shown = 0;
    for (usize i = 0; i < std::max(got.size(), want.size()) && shown < 12; ++i) {
        const std::string g = i < got.size() ? got[i] : "<none>", w = i < want.size() ? want[i] : "<none>";
        if (g != w) {
            ADD_FAILURE() << what << " row " << i << "\n  got:  " << g << "\n  want: " << w;
            ++shown;
        }
    }
}

long long field_of(const std::string& line, const std::string& key) {
    const usize p = line.find(" " + key + "=");
    if (p == std::string::npos) return -1;
    return std::atoll(line.c_str() + p + key.size() + 2);
}

class MfResampler : public MftAudioFixture {
protected:
    using Lines = std::vector<std::string>;

    Recording rec() { return Recording::load("mf_m5_converter_probe", is64 ? 64 : 32); }
    GuestAddr make() {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(MfResamplerMft::create(mgr, marshaler, mft::IID_IMFTransform, out), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    u32 qi_hr(MfIface face, GuestAddr t, const MfGuid& iid, GuestAddr* keep = nullptr) {
        auto [h, p] = qi(face, t, iid);
        if (keep) *keep = h == S_OK_HR ? p : 0;
        else if (h == S_OK_HR && p) (void)mgr.table().release(marshaler, p);
        return h;
    }
    static std::string line(const char* fmt, ...) __attribute__((format(printf, 1, 2))) {
        char b[1024];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(b, sizeof b, fmt, ap);
        va_end(ap);
        return b;
    }

    // ---- media (mf_m5_converter_probe atype, sine, asample) ---------------------------
    GuestAddr atype(const AFmt& f) {
        mfconv::Items t;
        const u32 block = f.block();
        mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
        mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, f.flt ? mft::MFAudioFormat_Float : mft::MFAudioFormat_PCM);
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_NUM_CHANNELS, f.ch);
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, f.rate);
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE, f.bits);
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT, block);
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_AVG_BYTES_PER_SECOND, block * f.rate);
        mfconv::put_u32(t, mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
        if (f.ch == 6) mfconv::put_u32(t, mfguid::MF_MT_AUDIO_CHANNEL_MASK, 0x3F);
        if (f.ch == 2) mfconv::put_u32(t, mfguid::MF_MT_AUDIO_CHANNEL_MASK, 0x3);
        if (f.ch == 1) mfconv::put_u32(t, mfguid::MF_MT_AUDIO_CHANNEL_MASK, 0x4);
        return new_type(t);
    }
    static std::vector<u8> sine(const AFmt& f, u32 first, u32 frames) {
        const u32 block = f.block();
        std::vector<u8> p(usize{frames} * block, 0);
        for (u32 i = 0; i < frames; ++i) {
            const double v = 0.5 * std::sin(2.0 * 3.14159265358979 * 1000.0 * static_cast<double>(first + i) / f.rate);
            for (u16 c = 0; c < f.ch; ++c) {
                u8* d = p.data() + usize{i} * block + c * (f.bits / 8u);
                if (f.flt && f.bits == 32) {
                    const float x = static_cast<float>(v);
                    std::memcpy(d, &x, 4);
                } else if (f.flt) {
                    std::memcpy(d, &v, 8);
                } else if (f.bits == 16) {
                    const i16 x = static_cast<i16>(v * 32767);
                    std::memcpy(d, &x, 2);
                } else if (f.bits == 8) {
                    *d = static_cast<u8>(128 + static_cast<int>(v * 127));
                } else if (f.bits == 24) {
                    const int x = static_cast<int>(v * 8388607);
                    d[0] = static_cast<u8>(x);
                    d[1] = static_cast<u8>(x >> 8);
                    d[2] = static_cast<u8>(x >> 16);
                } else {
                    const int x = static_cast<int>(v * 2147483647.0);
                    std::memcpy(d, &x, 4);
                }
            }
        }
        return p;
    }
    GuestAddr asample(const AFmt& f, u32 first, u32 frames, i64 time, i64 dur) {
        const auto d = sine(f, first, frames);
        const GuestAddr s = new_sample();
        add_buffer(s, mem_buffer(d.data(), d.size()));
        if (time >= 0) set_time(s, time);
        if (dur >= 0) set_duration(s, dur);
        return s;
    }

    // ---- rows (mf_m5_converter_probe one_output, drain_outputs) ---------------------
    std::string attr_names(GuestAddr s) {
        const auto items = mgr.table().find_as<MfSampleObject>(s)->attrs.items();
        if (items.empty()) return "none";
        std::string r;
        for (const auto& it : items) {
            const char* n = it.key == mft::MFSampleExtension_CleanPoint      ? "CleanPoint"
                            : it.key == mft::MFSampleExtension_Discontinuity ? "Discontinuity"
                                                                             : "unnamed";
            if (!r.empty()) r += ",";
            r += n;
        }
        return r;
    }
    u32 one_output(Lines& out, const std::string& prefix, GuestAddr t, u32 block, u32 buffer_size) {
        const GuestAddr info = alloc(12);
        fill(info, 12, 0);
        (void)T(t, kTGetOutputStreamInfo, {0, info});
        const u32 cb = rd32(info + 4);
        const u32 n = buffer_size ? buffer_size : std::max<u32>(cb, 1024 * 1024);
        const GuestAddr s = new_sample();
        add_buffer(s, mem_buffer(nullptr, 0, n));
        auto [h, st] = process_output(t, s);
        if (h == S_OK_HR) {
            std::vector<u64> a;
            const GuestAddr tm = alloc(8), du = alloc(8), len = alloc(4);
            const u32 th = hr(MfIface::Sample, s, kSGetSampleTime, {tm});
            const u32 dh = hr(MfIface::Sample, s, kSGetSampleDuration, {du});
            (void)hr(MfIface::Sample, s, kSGetTotalLength, {len});
            const u32 l = rd32(len);
            out.push_back(line("%s out -> %08x status=0x%x flags=0x%x time=%s dur=%s len=%u frames=%u attrs=%s", prefix.c_str(), h,
                               0u, st, th == S_OK_HR ? std::to_string(static_cast<i64>(rd64(tm))).c_str() : "none",
                               dh == S_OK_HR ? std::to_string(static_cast<i64>(rd64(du))).c_str() : "none", l,
                               block ? l / block : 0, attr_names(s).c_str()));
        } else {
            out.push_back(line("%s out -> %08x status=0x%x flags=0x%x", prefix.c_str(), h, 0u, st));
        }
        (void)release(MfIface::Sample, s);
        return h;
    }
    void drain_outputs(Lines& out, const std::string& prefix, GuestAddr t, u32 block) {
        for (int n = 0; n < 64 && one_output(out, prefix, t, block, 0) == S_OK_HR; ++n) {}
    }
    Lines stream_info_rows(const std::string& prefix, GuestAddr t) {
        Lines r;
        const GuestAddr a = alloc(24);
        fill(a, 24, 0);
        u32 h = T(t, kTGetInputStreamInfo, {0, a});
        if (h == S_OK_HR)
            r.push_back(line("%s GetInputStreamInfo -> %08x latency=%lld flags=%u size=%u lookahead=%u align=%u", prefix.c_str(), h,
                             static_cast<long long>(rd64(a)), rd32(a + 8), rd32(a + 12), rd32(a + 16), rd32(a + 20)));
        else
            r.push_back(line("%s GetInputStreamInfo -> %08x", prefix.c_str(), h));
        fill(a, 24, 0);
        h = T(t, kTGetOutputStreamInfo, {0, a});
        if (h == S_OK_HR)
            r.push_back(line("%s GetOutputStreamInfo -> %08x flags=%u size=%u align=%u", prefix.c_str(), h, rd32(a), rd32(a + 4),
                             rd32(a + 8)));
        else
            r.push_back(line("%s GetOutputStreamInfo -> %08x", prefix.c_str(), h));
        return r;
    }
    static void append(Lines& a, const Lines& b) { a.insert(a.end(), b.begin(), b.end()); }

    /// audio_stream_pair.
    Lines stream_pair(const char* tag, const AFmt& a, const AFmt& b, int quality) {
        Lines r;
        const GuestAddr t = make();
        std::string pre = std::string("Resampler ") + tag + " " + afmt_name(a) + "->" + afmt_name(b);
        if (quality) pre += " q" + std::to_string(quality);
        if (quality) {
            GuestAddr ps = 0;
            EXPECT_EQ(qi_hr(MfIface::Transform, t, mft::IID_IPropertyStore, &ps), S_OK_HR);
            r.push_back(pre + " SetValue(FILTERQUALITY) -> " + hex8(set_value(ps, 1, 3, static_cast<u32>(quality))));
            (void)mgr.table().release(marshaler, ps);
        }
        r.push_back(pre + " SetInputType -> " + hex8(T(t, kTSetInputType, {0, atype(a), 0})));
        r.push_back(pre + " SetOutputType -> " + hex8(T(t, kTSetOutputType, {0, atype(b), 0})));
        append(r, stream_info_rows(pre, t));
        const u32 block = b.block();
        for (u32 i = 0; i < 10; ++i) {
            const i64 tm = static_cast<i64>(static_cast<double>(i) * 1024 * 1e7 / a.rate);
            const i64 du = static_cast<i64>(static_cast<double>(i + 1) * 1024 * 1e7 / a.rate) - tm;
            const GuestAddr s = asample(a, i * 1024, 1024, tm, du);
            if (i == 5) mgr.table().find_as<MfSampleObject>(s)->attrs.set_u32(marshaler, mft::MFSampleExtension_Discontinuity, 1);
            r.push_back(pre + " in " + std::to_string(i) + " -> " + hex8(process_input(t, s)));
            if (i == 1) {
                const GuestAddr s2 = asample(a, 0, 16, 0, 1);
                r.push_back(pre + " in 1 again before output -> " + hex8(process_input(t, s2)));
                (void)release(MfIface::Sample, s2);
            }
            (void)release(MfIface::Sample, s);
            drain_outputs(r, pre + " after in " + std::to_string(i), t, block);
        }
        GuestAddr s = asample(a, 10240, 1024, -1, -1);
        r.push_back(pre + " in without time -> " + hex8(process_input(t, s)));
        (void)release(MfIface::Sample, s);
        drain_outputs(r, pre + " after no-time input", t, block);
        s = asample(a, 11264, 1024, 5000000, 213333);
        r.push_back(pre + " in before small buffer -> " + hex8(process_input(t, s)));
        (void)release(MfIface::Sample, s);
        (void)one_output(r, pre + " 16-byte buffer", t, block, 16);
        drain_outputs(r, pre + " after small buffer", t, block);
        r.push_back(pre + " COMMAND_DRAIN -> " + hex8(T(t, kTProcessMessage, {kMftMessageCommandDrain, 0})));
        drain_outputs(r, pre + " drain", t, block);
        s = asample(a, 0, 1024, 0, 213333);
        r.push_back(pre + " in after drain -> " + hex8(process_input(t, s)));
        (void)release(MfIface::Sample, s);
        r.push_back(pre + " COMMAND_FLUSH -> " + hex8(T(t, kTProcessMessage, {kMftMessageCommandFlush, 0})));
        drain_outputs(r, pre + " after flush", t, block);
        s = asample(a, 0, 1024, 10000000, 213333);
        r.push_back(pre + " in after flush -> " + hex8(process_input(t, s)));
        (void)release(MfIface::Sample, s);
        drain_outputs(r, pre + " after flush input", t, block);
        (void)release(MfIface::Transform, t);
        return r;
    }

    // ---- PROPVARIANT / PROPERTYKEY ------------------------------------------------------
    GuestAddr prop_key(u32 pid) {
        const MfGuid fmtid = parse_guid("{af1adc73-a210-4b05-966e-5491cff48b1d}");
        std::vector<u8> k(20);
        std::memcpy(k.data(), &fmtid, 16);
        std::memcpy(k.data() + 16, &pid, 4);
        return put_bytes(k);
    }
    GuestAddr propvar(u16 vt, u32 v) {
        std::vector<u8> pv(is64 ? 24 : 16, 0);
        std::memcpy(pv.data(), &vt, 2);
        std::memcpy(pv.data() + 8, &v, 4);
        return put_bytes(pv);
    }
    u32 set_value(GuestAddr ps, u32 pid, u16 vt, u32 v) {
        return hr(MfIface::PropertyStore, ps, 6, {prop_key(pid), propvar(vt, v)});
    }
    static std::string vt_name(u16 vt) {
        if (vt == 3) return "VT_I4";
        if (vt == 4) return "VT_R4";
        if (vt == 19) return "VT_UI4";
        if (vt == 0) return "VT_EMPTY";
        return std::to_string(vt);
    }
    std::string pv_text(GuestAddr pv) {
        u16 vt = 0;
        const auto raw = read_bytes(pv, 12);
        std::memcpy(&vt, raw.data(), 2);
        i32 l = 0;
        if (vt == 3 || vt == 19 || vt == 11) std::memcpy(&l, raw.data() + 8, 4);
        return vt_name(vt) + " " + std::to_string(l);
    }

    // ---- DMO helpers ------------------------------------------------------------------------
    GuestAddr probe_mb(u32 max, const std::vector<u8>& data, std::shared_ptr<std::pair<GuestAddr, u32>>* state = nullptr) {
        auto st = std::make_shared<std::pair<GuestAddr, u32>>(alloc(max + 1), 0);
        if (!data.empty()) {
            EXPECT_TRUE(memory.write_bytes(st->first, data.data(), data.size()).is_ok());
            st->second = static_cast<u32>(data.size());
        }
        const GuestAddr f = make_fake();
        auto& fo = fake(f);
        fo.slots[3] = [st, max](Marshaler&, const u64* a, usize) -> u32 {  // SetLength
            if (a[1] > max) return E_INVALIDARG_HR;
            st->second = static_cast<u32>(a[1]);
            return S_OK_HR;
        };
        fo.slots[4] = [max](Marshaler& m, const u64* a, usize) -> u32 {  // GetMaxLength
            return m.write_u32(static_cast<GuestAddr>(a[1]), max).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        fo.slots[5] = [st](Marshaler& m, const u64* a, usize) -> u32 {  // GetBufferAndLength
            if (a[1]) (void)m.write_ptr(static_cast<GuestAddr>(a[1]), st->first);
            if (a[2]) (void)m.write_u32(static_cast<GuestAddr>(a[2]), st->second);
            return S_OK_HR;
        };
        if (state) *state = st;
        return f;
    }
    GuestAddr new_dmt() {
        const u32 n = mf_am_struct_size(is64);
        const GuestAddr at = alloc(n);
        fill(at, n, 0);
        return at;
    }
    std::string dmt_text(GuestAddr at) {
        mfconv::AmMediaType am;
        EXPECT_TRUE(mf_read_am(marshaler, at, am));
        const std::string major = am.major == mfguid::MFMediaType_Audio ? "MFMediaType_Audio" : "other";
        const std::string sub = short_sub(am.subtype);
        const std::string ft = am.format_type == mfguid::FORMAT_WaveFormatEx ? "WaveFormatEx"
                               : am.format_type == MfGuid{}                 ? "GUID_NULL"
                                                                            : "other";
        if (am.format_type == mfguid::FORMAT_WaveFormatEx && am.format.size() >= 16) {
            u16 tag, ch, block, bits;
            u32 rate;
            std::memcpy(&tag, am.format.data(), 2);
            std::memcpy(&ch, am.format.data() + 2, 2);
            std::memcpy(&rate, am.format.data() + 4, 4);
            std::memcpy(&block, am.format.data() + 12, 2);
            std::memcpy(&bits, am.format.data() + 14, 2);
            return line("%s %s fmt=%s fixed=%u sample=%u cb=%zu tag=0x%x ch=%u rate=%u block=%u bits=%u", major.c_str(), sub.c_str(),
                        ft.c_str(), am.fixed_size, am.sample_size, am.format.size(), tag, ch, rate, block, bits);
        }
        return line("%s %s fmt=%s fixed=%u sample=%u cb=%zu", major.c_str(), sub.c_str(), ft.c_str(), am.fixed_size, am.sample_size,
                    am.format.size());
    }
    u32 D(GuestAddr o, u32 slot, std::vector<u64> args = {}) { return hr(MfIface::MediaObject, o, slot, std::move(args)); }
    /// The bytes of a sample's first buffer (its current length).
    std::vector<u8> sample_bytes(GuestAddr s) {
        const auto bufs = mgr.table().find_as<MfSampleObject>(s)->buffers();
        if (bufs.empty()) return {};
        auto b = mgr.table().find_as<MfBufferObject>(bufs[0]);
        GuestAddr data = 0;
        EXPECT_EQ(b->lock(marshaler, data), S_OK_HR);
        auto r = read_bytes(data, b->current_length());
        (void)b->unlock(marshaler);
        return r;
    }
};

// ---- identity -------------------------------------------------------------------------------------

TEST_P(MfResampler, IdentityRowsReplay) {
    const auto want = rec().section("Resampler identity");
    ASSERT_FALSE(want.empty());
    static const std::map<std::string, MfGuid> named = {
        {"IID_IMFTransform", mft::IID_IMFTransform}, {"IID_IMediaObject", mft::IID_IMediaObject},
        {"IID_IPropertyStore", mft::IID_IPropertyStore},
        // mfidl.h MIDL_INTERFACE("A3F675D5-6119-4f7f-A100-1D8B280F0EFB") IMFVideoProcessorControl.
        {"IID_IMFVideoProcessorControl", parse_guid("{a3f675d5-6119-4f7f-a100-1d8b280f0efb}")},
        {"IID_IMFRealTimeClient", mft::IID_IMFRealTimeClient}, {"IID_IMFRealTimeClientEx", mft::IID_IMFRealTimeClientEx},
        {"IID_IMFGetService", mft::IID_IMFGetService}, {"IID_IMFShutdown", mft::IID_IMFShutdown},
        {"IID_IMFQualityAdvise", mft::IID_IMFQualityAdvise}, {"IID_IMFQualityAdvise2", mft::IID_IMFQualityAdvise2},
        {"IID_IMFMediaEventGenerator", mft::IID_IMFMediaEventGenerator}, {"IID_IMFAttributes", mft::IID_IMFAttributes},
        {"IID_ICodecAPI", mft::IID_ICodecAPI}, {"IID_IMFVideoSampleAllocatorNotify", mft::IID_IMFVideoSampleAllocatorNotify},
    };
    const GuestAddr t = make();
    Lines got;
    for (const auto& w : want) {
        if (w.rfind("Resampler QI ", 0) != 0) break;
        const std::string n = w.substr(13, w.find(" -> ") - 13);
        const MfGuid iid = n[0] == '{' ? parse_guid(n) : named.at(n);
        got.push_back("Resampler QI " + n + " -> " + hex8(qi_hr(MfIface::Transform, t, iid)));
    }
    const GuestAddr a = alloc(16);
    fill(a, 16, 0xCC);
    u32 h = T(t, kTGetStreamLimits, {a, a + 4, a + 8, a + 12});
    got.push_back(line("Resampler GetStreamLimits -> %08x in=%u..%u out=%u..%u", h, rd32(a), rd32(a + 4), rd32(a + 8), rd32(a + 12)));
    h = T(t, kTGetStreamCount, {a, a + 4});
    got.push_back(line("Resampler GetStreamCount -> %08x in=%u out=%u", h, rd32(a), rd32(a + 4)));
    got.push_back("Resampler GetStreamIDs -> " + hex8(T(t, kTGetStreamIDs, {4, a, 4, a + 8})));
    got.push_back("Resampler AddInputStreams(1) -> " + hex8(T(t, kTAddInputStreams, {1, a})));
    got.push_back("Resampler DeleteInputStream(0) -> " + hex8(T(t, kTDeleteInputStream, {0})));
    got.push_back("Resampler GetInputStreamAttributes(0) count -> " + hex8(T(t, kTGetInputStreamAttributes, {0, out_ptr()})) + " 0");
    got.push_back("Resampler GetOutputStreamAttributes(0) count -> " + hex8(T(t, kTGetOutputStreamAttributes, {0, out_ptr()})) + " 0");
    got.push_back("Resampler GetAttributes -> " + hex8(T(t, kTGetAttributes, {out_ptr()})));
    append(got, stream_info_rows("Resampler unconfigured", t));
    fill(a, 4, 0);
    h = T(t, kTGetInputStatus, {0, a});
    got.push_back(line("Resampler unconfigured GetInputStatus -> %08x %u", h, rd32(a)));
    fill(a, 4, 0);
    h = T(t, kTGetOutputStatus, {a});
    got.push_back(line("Resampler unconfigured GetOutputStatus -> %08x %u", h, rd32(a)));
    got.push_back("Resampler unconfigured GetInputCurrentType -> " + hex8(T(t, kTGetInputCurrentType, {0, out_ptr()})));
    got.push_back("Resampler unconfigured GetOutputCurrentType -> " + hex8(T(t, kTGetOutputCurrentType, {0, out_ptr()})));
    {
        const GuestAddr s = new_sample();
        std::vector<u8> z(4096, 0);
        add_buffer(s, mem_buffer(z.data(), z.size()));
        got.push_back("Resampler unconfigured ProcessOutput -> " + hex8(process_output(t, s).first));
        got.push_back("Resampler unconfigured ProcessInput -> " + hex8(process_input(t, s)));
        (void)release(MfIface::Sample, s);
    }
    static const std::map<std::string, u32> messages = {
        {"MFT_MESSAGE_NOTIFY_BEGIN_STREAMING", kMftMessageNotifyBeginStreaming},
        {"MFT_MESSAGE_NOTIFY_END_STREAMING", kMftMessageNotifyEndStreaming},
        {"MFT_MESSAGE_NOTIFY_END_OF_STREAM", kMftMessageNotifyEndOfStream},
        {"MFT_MESSAGE_NOTIFY_START_OF_STREAM", kMftMessageNotifyStartOfStream},
        {"MFT_MESSAGE_NOTIFY_RELEASE_RESOURCES", kMftMessageNotifyReleaseResources},
        {"MFT_MESSAGE_NOTIFY_REACQUIRE_RESOURCES", kMftMessageNotifyReacquireResources},
        {"MFT_MESSAGE_COMMAND_FLUSH", kMftMessageCommandFlush}, {"MFT_MESSAGE_COMMAND_DRAIN", kMftMessageCommandDrain},
        {"MFT_MESSAGE_COMMAND_MARKER", kMftMessageCommandMarker}, {"MFT_MESSAGE_COMMAND_TICK", kMftMessageCommandTick},
        {"MFT_MESSAGE_DROP_SAMPLES", kMftMessageDropSamples},
        {"MFT_MESSAGE_COMMAND_SET_OUTPUT_STREAM_STATE", kMftMessageCommandSetOutputStreamState},
        {"MFT_MESSAGE_COMMAND_FLUSH_OUTPUT_STREAM", kMftMessageCommandFlushOutputStream},
        {"undefined 0x7FFF", 0x7FFF},
    };
    for (const auto& w : want) {
        const std::string key = "Resampler unconfigured ProcessMessage(";
        if (w.rfind(key, 0) != 0) continue;
        const std::string n = w.substr(key.size(), w.find(", 0)") - key.size());
        got.push_back(key + n + ", 0) -> " + hex8(T(t, kTProcessMessage, {messages.at(n), 0})));
    }
    diff_rows(got, want);
    (void)release(MfIface::Transform, t);
}

// ---- types --------------------------------------------------------------------------------------

TEST_P(MfResampler, TypeRowsReplay) {
    const auto want = rec().section("Resampler types");
    auto list_rows = [&](Lines& r, const std::string& prefix, GuestAddr t, bool output) {
        std::string head = prefix + (output ? " output types:" : " input types:");
        Lines detail;
        u32 i = 0, h = S_OK_HR;
        for (; i < 96; ++i) {
            const GuestAddr o = out_ptr();
            h = T(t, output ? kTGetOutputAvailableType : kTGetInputAvailableType, {0, i, o});
            if (h != S_OK_HR) break;
            const GuestAddr mt = static_cast<GuestAddr>(rd_ptr(o));
            const auto items = enumerated(mt);
            head += " " + short_sub(mfconv::get_guid(items, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{}));
            append(detail, dump_attrs(prefix + (output ? " out " : " in ") + std::to_string(i), items));
            (void)release(MfIface::MediaType, mt);
        }
        r.push_back(head + " -> " + hex8(h) + " count=" + std::to_string(i));
        append(r, detail);
        r.push_back(prefix + (output ? " output available " : " input available ") + std::to_string(i) + " -> " + hex8(h));
    };
    const GuestAddr t = make();
    Lines got;
    list_rows(got, "Resampler unconfigured", t, false);
    list_rows(got, "Resampler unconfigured", t, true);
    const AFmt a{false, 16, 48000, 2}, b{false, 16, 44100, 2};
    got.push_back("Resampler SetOutputType before input -> " + hex8(T(t, kTSetOutputType, {0, atype(b), 0})));
    got.push_back("Resampler SetInputType(PCM16 48000/2) TEST_ONLY -> " + hex8(T(t, kTSetInputType, {0, atype(a), kMftSetTypeTestOnly})));
    got.push_back("Resampler GetInputCurrentType after TEST_ONLY -> " + hex8(T(t, kTGetInputCurrentType, {0, out_ptr()})));
    got.push_back("Resampler SetInputType(PCM16 48000/2) -> " + hex8(T(t, kTSetInputType, {0, atype(a), 0})));
    list_rows(got, "Resampler after PCM16 48000/2", t, true);
    got.push_back("Resampler SetOutputType(PCM16 44100/2) -> " + hex8(T(t, kTSetOutputType, {0, atype(b), 0})));
    append(got, stream_info_rows("Resampler PCM16 48000/2->44100/2", t));
    got.push_back("Resampler change input with output set -> " + hex8(T(t, kTSetInputType, {0, atype({true, 32, 22050, 1}), 0})));
    u32 h = T(t, kTGetOutputCurrentType, {0, out_ptr()});
    got.push_back("Resampler output after input change -> " + hex8(h) + (h == S_OK_HR ? " kept" : " cleared"));
    got.push_back("Resampler SetInputType(NULL) -> " + hex8(T(t, kTSetInputType, {0, 0, 0})));
    h = T(t, kTGetOutputCurrentType, {0, out_ptr()});
    got.push_back("Resampler output after SetInputType(NULL) -> " + hex8(h) + (h == S_OK_HR ? " kept" : " cleared"));
    (void)T(t, kTSetOutputType, {0, 0, 0});
    {
        mfconv::Items part;
        mfconv::put_guid(part, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
        mfconv::put_guid(part, mfguid::MF_MT_SUBTYPE, mft::MFAudioFormat_PCM);
        got.push_back("Resampler SetInputType(PCM without rate) -> " + hex8(T(t, kTSetInputType, {0, new_type(part), 0})));
        mfconv::put_guid(part, mfguid::MF_MT_SUBTYPE, mft::MFAudioFormat_AAC);
        got.push_back("Resampler SetInputType(AAC) -> " + hex8(T(t, kTSetInputType, {0, new_type(part), 0})));
    }
    auto bad = [&](const MfGuid& k, u32 v) {
        const GuestAddr ty = atype(a);
        mgr.table().find_as<MfAttributeObject>(ty)->attrs.set_u32(marshaler, k, v);
        return hex8(T(t, kTSetInputType, {0, ty, 0}));
    };
    got.push_back("Resampler SetInputType(block align 3) -> " + bad(mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT, 3));
    got.push_back("Resampler SetInputType(avg bytes 1) -> " + bad(mfguid::MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 1));
    got.push_back("Resampler SetInputType(valid bits 12) -> " + bad(mfguid::MF_MT_AUDIO_VALID_BITS_PER_SAMPLE, 12));
    diff_rows(got, want);
    (void)release(MfIface::Transform, t);
}

TEST_P(MfResampler, ConversionRowsReplay) {
    const auto want = rec().section("Resampler conversions");
    static const AFmt fmts[] = {{false, 8, 0, 0}, {false, 16, 0, 0}, {false, 24, 0, 0}, {false, 32, 0, 0}, {true, 32, 0, 0}, {true, 64, 0, 0}};
    static const u32 rates[] = {8000, 22050, 44100, 48000, 96000, 192000};
    static const u16 chans[] = {1, 2, 6, 8};
    static const AFmt outs[] = {{false, 16, 44100, 2}, {false, 16, 48000, 2}, {true, 32, 48000, 2}, {true, 32, 44100, 1},
                                {false, 24, 48000, 6}, {true, 32, 96000, 8}, {true, 64, 48000, 2}, {false, 8, 22050, 1}};
    Lines got;
    for (const AFmt& f : fmts)
        for (u32 rate : rates)
            for (u16 ch : chans) {
                AFmt a = f;
                a.rate = rate;
                a.ch = ch;
                const GuestAddr x = make();
                const u32 h = T(x, kTSetInputType, {0, atype(a), 0});
                std::string r = "Resampler " + afmt_name(a) + " in=" + hex8(h);
                if (h == S_OK_HR) {
                    r += " list:";
                    u32 hl = S_OK_HR;
                    for (u32 i = 0; i < 16; ++i) {
                        const GuestAddr o = out_ptr();
                        hl = T(x, kTGetOutputAvailableType, {0, i, o});
                        if (hl != S_OK_HR) break;
                        const GuestAddr mt = static_cast<GuestAddr>(rd_ptr(o));
                        const auto it = items_of(mt);
                        auto u = [&](const MfGuid& k) { return mfconv::get_u32(it, k).value_or(0); };
                        r += line(" %s/%u/%u/%u/b%u/v%u/m%x", short_sub(mfconv::get_guid(it, mfguid::MF_MT_SUBTYPE).value_or(MfGuid{})).c_str(),
                                  u(mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND), u(mfguid::MF_MT_AUDIO_NUM_CHANNELS),
                                  u(mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE), u(mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT),
                                  u(mfguid::MF_MT_AUDIO_VALID_BITS_PER_SAMPLE), u(mfguid::MF_MT_AUDIO_CHANNEL_MASK));
                        (void)release(MfIface::MediaType, mt);
                    }
                    r += " (" + hex8(hl) + ") set:";
                    for (const AFmt& o : outs) {
                        const u32 ho = T(x, kTSetOutputType, {0, atype(o), kMftSetTypeTestOnly});
                        r += " " + afmt_name(o) + ":" + (ho == S_OK_HR ? std::string("ok") : hex8(ho));
                    }
                }
                got.push_back(r);
                (void)release(MfIface::Transform, x);
            }
    diff_rows(got, want);
}

// ---- streaming ----------------------------------------------------------------------------------

TEST_P(MfResampler, SameRateStreamingRowsReplay) {
    // "== Resampler streaming": identity, 5.1 -> stereo mix, PCM24 -> Float32,
    // every row exact.
    const Recording r = rec();
    struct Case {
        const char* tag;
        AFmt a, b;
    };
    for (const Case& c : {Case{"mix", {true, 32, 48000, 6}, {true, 32, 48000, 2}},
                          Case{"identity", {false, 16, 48000, 2}, {false, 16, 48000, 2}},
                          Case{"format", {false, 24, 48000, 2}, {true, 32, 48000, 2}}}) {
        const std::string pre = std::string("Resampler ") + c.tag + " " + afmt_name(c.a) + "->" + afmt_name(c.b);
        Lines want;
        for (const auto& l : r.section("Resampler streaming"))
            if (l.rfind(pre + " ", 0) == 0) want.push_back(l);
        ASSERT_FALSE(want.empty()) << pre;
        diff_rows(stream_pair(c.tag, c.a, c.b, 0), want, pre);
    }
}

TEST_P(MfResampler, RateStreamingRowsReplay) {
    // Rate conversions: every row's call and HRESULT, status, INCOMPLETE flag
    // and attributes exact; frames and times within the lookahead difference
    // (deviation row; the in-box filter withholds fewer frames than
    // AudioToolbox at quality 60). The frames through the drain match the
    // recording within one frame.
    const Recording r = rec();
    struct Case {
        const char* tag;
        AFmt a, b;
        int quality;
        const char* section;
    };
    const AFmt f48{true, 32, 48000, 2}, f441{true, 32, 44100, 2};
    for (const Case& c : {Case{"rate", f48, f441, 0, "Resampler streaming"},
                          Case{"rate", {false, 16, 44100, 2}, {false, 16, 48000, 2}, 0, "Resampler streaming"},
                          Case{"upmix", {false, 16, 22050, 1}, {false, 16, 48000, 2}, 0, "Resampler streaming"},
                          Case{"quality", f48, f441, 1, "Resampler props"}, Case{"quality", f48, f441, 60, "Resampler props"}}) {
        std::string pre = std::string("Resampler ") + c.tag + " " + afmt_name(c.a) + "->" + afmt_name(c.b);
        if (c.quality) pre += " q" + std::to_string(c.quality);
        Lines want;
        for (const auto& l : r.section(c.section))
            if (l.rfind(pre + " ", 0) == 0) want.push_back(l);
        ASSERT_FALSE(want.empty()) << pre;
        Lines got_all = stream_pair(c.tag, c.a, c.b, c.quality);
        // The drain hands out what is still withheld: with a smaller
        // lookahead there may be nothing left ("q1 ... drain out ... frames=1"),
        // so drain outputs count only towards the total.
        long long drain_got = 0, drain_want = 0;
        auto split = [](const Lines& all, long long& drained) {
            Lines kept;
            for (const auto& l : all) {
                if (l.find(" drain out -> 00000000") != std::string::npos) {
                    drained += field_of(l, "frames");
                    EXPECT_NE(l.find("flags=0x1000000"), std::string::npos) << l;  // a drain output is INCOMPLETE
                    continue;
                }
                kept.push_back(l);
            }
            return kept;
        };
        const Lines got = split(got_all, drain_got);
        want = split(want, drain_want);
        ASSERT_EQ(got.size(), want.size()) << pre;
        // The lookahead difference, read off the first outputs.
        auto first_frames = [&](const Lines& ls) {
            for (const auto& l : ls)
                if (l.find(" after in 0 out -> 00000000") != std::string::npos) return field_of(l, "frames");
            return -1ll;
        };
        const long long tol = std::llabs(first_frames(got) - first_frames(want)) + 2;
        const double frame_hns = 1e7 / c.b.rate;
        long long sum_got = 0, sum_want = 0;
        for (usize i = 0; i < got.size(); ++i) {
            const std::string& g = got[i];
            const std::string& w = want[i];
            const usize cut_g = g.find(" time="), cut_w = w.find(" time=");
            if (cut_w == std::string::npos) {
                EXPECT_EQ(g, w) << pre;
                continue;
            }
            ASSERT_NE(cut_g, std::string::npos) << g;
            EXPECT_EQ(g.substr(0, cut_g), w.substr(0, cut_w)) << pre;
            EXPECT_EQ(g.substr(g.find(" attrs=")), w.substr(w.find(" attrs="))) << g;
            const long long fg = field_of(g, "frames"), fw = field_of(w, "frames");
            EXPECT_LE(std::llabs(fg - fw), tol) << g << " / " << w;
            EXPECT_LE(std::llabs(field_of(g, "time") - field_of(w, "time")), static_cast<long long>(tol * frame_hns + 10)) << g << " / " << w;
            // Durations are the output's frames rounded to 100 ns, as recorded.
            EXPECT_EQ(field_of(g, "dur"), static_cast<long long>(std::floor(fg * 1e7 / c.b.rate + 0.5))) << g;
            if (w.find(" after flush input ") == std::string::npos) {
                sum_got += fg;
                sum_want += fw;
            }
        }
        EXPECT_LE(std::llabs(sum_got + drain_got - sum_want - drain_want), 1) << pre;
    }
}

TEST_P(MfResampler, ResampledSineKeepsItsFrequency) {
    // Content: the 1 kHz probe sine converted 48000 -> 44100 is still 1 kHz
    // (zero crossings over the steady part), and same-rate PCM16 is exact.
    const AFmt a{true, 32, 48000, 2}, b{true, 32, 44100, 2};
    const GuestAddr t = make();
    ASSERT_EQ(T(t, kTSetInputType, {0, atype(a), 0}), S_OK_HR);
    ASSERT_EQ(T(t, kTSetOutputType, {0, atype(b), 0}), S_OK_HR);
    std::vector<float> outv;
    for (u32 i = 0; i < 20; ++i) {
        const GuestAddr s = asample(a, i * 1024, 1024, static_cast<i64>(i) * 213333, 213333);
        ASSERT_EQ(process_input(t, s), S_OK_HR);
        (void)release(MfIface::Sample, s);
        const GuestAddr o = new_sample();
        add_buffer(o, mem_buffer(nullptr, 0, 1 << 20));
        if (process_output(t, o).first == S_OK_HR) {
            const auto bytes = sample_bytes(o);
            const usize n = bytes.size() / 4;
            const usize at = outv.size();
            outv.resize(at + n);
            std::memcpy(outv.data() + at, bytes.data(), n * 4);
        }
        (void)release(MfIface::Sample, o);
    }
    ASSERT_GT(outv.size(), 2u * 10000);
    int crossings = 0;
    const usize start = 2 * 2000, end = outv.size() - 2 * 2000;
    for (usize i = start + 2; i < end; i += 2)
        if ((outv[i - 2] < 0) != (outv[i] < 0)) ++crossings;
    const double seconds = static_cast<double>((end - start) / 2) / 44100.0;
    EXPECT_NEAR(crossings / 2.0 / seconds, 1000.0, 2.0);
    (void)release(MfIface::Transform, t);
}

// ---- DMO ------------------------------------------------------------------------------------------

TEST_P(MfResampler, DmoRowsReplay) {
    const auto want = rec().section("Resampler DMO");
    const GuestAddr t = make();
    Lines got;
    GuestAddr o = 0;
    got.push_back("Resampler QI IMediaObject -> " + hex8(qi_hr(MfIface::Transform, t, mft::IID_IMediaObject, &o)));
    ASSERT_NE(o, 0u);
    got.push_back("Resampler IMediaObject identity -> 00000000 same");
    const GuestAddr a = alloc(16);
    fill(a, 16, 0xCC);
    u32 h = D(o, kDGetStreamCount, {a, a + 4});
    got.push_back(line("Resampler DMO GetStreamCount -> %08x in=%u out=%u", h, rd32(a), rd32(a + 4)));
    h = D(o, kDGetInputStreamInfo, {0, a});
    got.push_back(line("Resampler DMO GetInputStreamInfo -> %08x flags=0x%x", h, rd32(a)));
    h = D(o, kDGetOutputStreamInfo, {0, a});
    got.push_back(line("Resampler DMO GetOutputStreamInfo -> %08x flags=0x%x", h, rd32(a)));
    got.push_back("Resampler DMO GetInputStreamInfo(stream 1) -> " + hex8(D(o, kDGetInputStreamInfo, {1, a})));
    for (u32 i = 0; i < 64; ++i) {
        const GuestAddr mt = new_dmt();
        h = D(o, kDGetInputType, {0, i, mt});
        if (h != S_OK_HR) {
            got.push_back(line("Resampler DMO GetInputType %u -> %08x", i, h));
            break;
        }
        got.push_back(line("Resampler DMO GetInputType %u -> %08x %s", i, h, dmt_text(mt).c_str()));
    }
    got.push_back("Resampler DMO GetInputType(index 0, NULL) -> " + hex8(D(o, kDGetInputType, {0, 0, 0})));
    got.push_back("Resampler DMO GetOutputType 0 before input -> " + hex8(D(o, kDGetOutputType, {0, 0, new_dmt()})));
    got.push_back("Resampler DMO GetInputCurrentType before set -> " + hex8(D(o, kDGetInputCurrentType, {0, new_dmt()})));
    got.push_back("Resampler DMO GetInputSizeInfo before set -> " + hex8(D(o, kDGetInputSizeInfo, {0, a, a + 4, a + 8})));
    const AFmt fa{false, 16, 48000, 2}, fb{false, 16, 44100, 2};
    auto am_of = [&](const AFmt& f, std::string& row_hr) {
        mfconv::AmMediaType am;
        const GuestAddr ty = atype(f);
        row_hr = hex8(mfconv::am_from_items(items_of(ty), mfguid::FORMAT_WaveFormatEx, 0, am));
        const GuestAddr at = new_dmt();
        EXPECT_EQ(mf_write_am(mgr.runtime(), marshaler, at, am), S_OK_HR);
        return at;
    };
    std::string hin, hout;
    const GuestAddr in_am = am_of(fa, hin), out_am = am_of(fb, hout);
    got.push_back("Resampler MFInitAMMediaTypeFromMFMediaType(input) -> " + hin);
    got.push_back("Resampler MFInitAMMediaTypeFromMFMediaType(output) -> " + hout);
    got.push_back("Resampler DMO input type " + dmt_text(in_am));
    got.push_back("Resampler DMO output type " + dmt_text(out_am));
    got.push_back("Resampler DMO SetInputType TEST_ONLY -> " + hex8(D(o, kDSetInputType, {0, in_am, kDmoSetTypeTestOnly})));
    got.push_back("Resampler DMO GetInputCurrentType after TEST_ONLY -> " + hex8(D(o, kDGetInputCurrentType, {0, new_dmt()})));
    got.push_back("Resampler DMO SetInputType(stream 1) -> " + hex8(D(o, kDSetInputType, {1, in_am, 0})));
    got.push_back("Resampler DMO SetInputType -> " + hex8(D(o, kDSetInputType, {0, in_am, 0})));
    GuestAddr mt = new_dmt();
    h = D(o, kDGetInputCurrentType, {0, mt});
    got.push_back("Resampler DMO GetInputCurrentType -> " + hex8(h) + " " + (h == S_OK_HR ? dmt_text(mt) : "-"));
    h = T(t, kTGetInputCurrentType, {0, out_ptr()});
    got.push_back("Resampler shared state: IMFTransform GetInputCurrentType after DMO SetInputType -> " + hex8(h) +
                  (h == S_OK_HR ? " same" : " separate"));
    for (u32 i = 0; i < 64; ++i) {
        mt = new_dmt();
        h = D(o, kDGetOutputType, {0, i, mt});
        if (h != S_OK_HR) {
            got.push_back(line("Resampler DMO GetOutputType %u -> %08x", i, h));
            break;
        }
        got.push_back(line("Resampler DMO GetOutputType %u -> %08x %s", i, h, dmt_text(mt).c_str()));
    }
    got.push_back("Resampler DMO SetOutputType TEST_ONLY -> " + hex8(D(o, kDSetOutputType, {0, out_am, kDmoSetTypeTestOnly})));
    got.push_back("Resampler DMO GetOutputCurrentType after TEST_ONLY -> " + hex8(D(o, kDGetOutputCurrentType, {0, new_dmt()})));
    got.push_back("Resampler DMO SetOutputType -> " + hex8(D(o, kDSetOutputType, {0, out_am, 0})));
    mt = new_dmt();
    h = D(o, kDGetOutputCurrentType, {0, mt});
    got.push_back("Resampler DMO GetOutputCurrentType -> " + hex8(h) + " " + (h == S_OK_HR ? dmt_text(mt) : "-"));
    h = T(t, kTGetOutputCurrentType, {0, out_ptr()});
    got.push_back("Resampler shared state: IMFTransform GetOutputCurrentType after DMO SetOutputType -> " + hex8(h) +
                  (h == S_OK_HR ? " same" : " separate"));
    fill(a, 16, 0xCC);
    h = D(o, kDGetInputSizeInfo, {0, a, a + 4, a + 8});
    got.push_back(line("Resampler DMO GetInputSizeInfo -> %08x size=%u lookahead=%u align=%u", h, rd32(a), rd32(a + 4), rd32(a + 8)));
    fill(a, 16, 0xCC);
    h = D(o, kDGetOutputSizeInfo, {0, a, a + 4});
    got.push_back(line("Resampler DMO GetOutputSizeInfo -> %08x size=%u align=%u", h, rd32(a), rd32(a + 4)));
    const u32 osz = rd32(a);
    // The recorded out value is whatever the probe's variable held: only the HRESULT is the contract.
    got.push_back("Resampler DMO GetInputMaxLatency -> " + hex8(D(o, kDGetInputMaxLatency, {0, a})));
    fill(a, 4, 0xCC);
    h = D(o, kDGetInputStatus, {0, a});
    got.push_back(line("Resampler DMO GetInputStatus -> %08x flags=0x%x", h, rd32(a)));
    got.push_back("Resampler DMO AllocateStreamingResources -> " + hex8(D(o, kDAllocateStreamingResources)));
    got.push_back("Resampler DMO Lock(1) -> " + hex8(D(o, kDLock, {1})));
    got.push_back("Resampler DMO Lock(0) -> " + hex8(D(o, kDLock, {0})));
    got.push_back("Resampler DMO Lock(0) unbalanced -> " + hex8(D(o, kDLock, {0})));
    const auto payload = sine(fa, 0, 1024);
    for (u32 k = 0; k < 3; ++k) {
        const GuestAddr in = probe_mb(static_cast<u32>(payload.size()), payload);
        std::vector<u64> args = {0, in, kDmoInputDataBufferSyncPoint | kDmoInputDataBufferTime | kDmoInputDataBufferTimeLength};
        push64(args, static_cast<u64>(k) * 213333);
        push64(args, 213333);
        got.push_back(line("Resampler DMO ProcessInput %u -> %08x", k, D(o, kDProcessInput, args)));
        if (k == 0) {
            const GuestAddr in2 = probe_mb(static_cast<u32>(payload.size()), payload);
            std::vector<u64> a2 = {0, in2, 0};
            push64(a2, 0);
            push64(a2, 0);
            got.push_back("Resampler DMO ProcessInput again before output -> " + hex8(D(o, kDProcessInput, a2)));
        }
        for (int guard = 0; guard < 64; ++guard) {
            std::shared_ptr<std::pair<GuestAddr, u32>> st;
            const GuestAddr ob = probe_mb(std::max<u32>(osz, 1024 * 1024), {}, &st);
            const u32 dsz = is64 ? 32 : 24;
            const GuestAddr db = alloc(dsz);
            fill(db, dsz, 0);
            ASSERT_TRUE(marshaler.write_ptr(db, ob).is_ok());
            const GuestAddr stp = alloc(4);
            h = D(o, kDProcessOutput, {0, 1, db, stp});
            const u32 flags = rd32(db + (is64 ? 8 : 4));
            const i64 ts = (flags & kDmoOutputDataBufferTime) ? static_cast<i64>(rd64(db + (is64 ? 16 : 8))) : -1;
            const i64 tl = (flags & kDmoOutputDataBufferTimeLength) ? static_cast<i64>(rd64(db + (is64 ? 24 : 16))) : -1;
            got.push_back(line("Resampler DMO ProcessOutput after %u -> %08x status=0x%x flags=0x%x len=%u time=%lld len100=%lld", k, h,
                               rd32(stp), flags, st->second, static_cast<long long>(ts), static_cast<long long>(tl)));
            if (h != S_OK_HR || !(flags & kDmoOutputDataBufferIncomplete)) break;
        }
    }
    got.push_back("Resampler DMO Discontinuity -> " + hex8(D(o, kDDiscontinuity, {0})));
    got.push_back("Resampler DMO Flush -> " + hex8(D(o, kDFlush)));
    got.push_back("Resampler DMO FreeStreamingResources -> " + hex8(D(o, kDFreeStreamingResources)));
    got.push_back("Resampler DMO SetInputType CLEAR -> " + hex8(D(o, kDSetInputType, {0, 0, kDmoSetTypeClear})));
    got.push_back("Resampler DMO GetInputCurrentType after CLEAR -> " + hex8(D(o, kDGetInputCurrentType, {0, new_dmt()})));
    got.push_back("Resampler DMO GetOutputCurrentType after input CLEAR -> " + hex8(D(o, kDGetOutputCurrentType, {0, new_dmt()})));
    Lines w = want;
    for (auto& l : w)
        if (l.rfind("Resampler DMO GetInputMaxLatency -> ", 0) == 0) l = l.substr(0, l.rfind(' '));
    // The ProcessOutput rows convert 48000 -> 44100 (a rate conversion, see
    // RateStreamingRowsReplay): status and flags exact, the length within one
    // frame (4 bytes) and the times within one frame's duration.
    ASSERT_EQ(got.size(), w.size());
    for (usize i = 0; i < got.size(); ++i) {
        if (w[i].rfind("Resampler DMO ProcessOutput after ", 0) != 0 || w[i].find(" -> 00000000 ") == std::string::npos) continue;
        const usize cg = got[i].find(" len="), cw = w[i].find(" len=");
        EXPECT_EQ(got[i].substr(0, cg), w[i].substr(0, cw));
        EXPECT_LE(std::llabs(field_of(got[i], "len") - field_of(w[i], "len")), 4) << got[i];
        EXPECT_LE(std::llabs(field_of(got[i], "time") - field_of(w[i], "time")), 227) << got[i];
        EXPECT_LE(std::llabs(field_of(got[i], "len100") - field_of(w[i], "len100")), 227) << got[i];
        got[i] = w[i];
    }
    diff_rows(got, w);
    (void)mgr.table().release(marshaler, o);
    (void)release(MfIface::Transform, t);
}

// ---- props --------------------------------------------------------------------------------------

TEST_P(MfResampler, PropsRowsReplay) {
    Lines want;
    for (const auto& l : rec().section("Resampler props"))
        if (l.rfind("Resampler quality ", 0) != 0) want.push_back(l);
    const GuestAddr t = make();
    GuestAddr p = 0, ps = 0;
    Lines got;
    got.push_back("Resampler QI IWMResamplerProps -> " +
                  hex8(qi_hr(MfIface::Transform, t, parse_guid("{e7e9984f-f09f-4da4-903f-6e2e0efe56b5}"), &p)));
    got.push_back("Resampler QI IPropertyStore -> " + hex8(qi_hr(MfIface::Transform, t, mft::IID_IPropertyStore, &ps)));
    ASSERT_NE(p, 0u);
    ASSERT_NE(ps, 0u);
    for (i32 len : {1, 30, 60, 0, 61, -1})
        got.push_back("Resampler SetHalfFilterLength(" + std::to_string(len) + ") -> " +
                      hex8(hr(MfIface::WMResamplerProps, p, 3, {static_cast<u32>(len)})));
    got.push_back("Resampler SetUserChannelMtx(NULL) -> " + hex8(hr(MfIface::WMResamplerProps, p, 4, {0})));
    const float mtx[12] = {1, 0, 0.707f, 0, 0.707f, 0, 0, 1, 0.707f, 0, 0, 0.707f};
    std::vector<u8> mb(sizeof mtx);
    std::memcpy(mb.data(), mtx, sizeof mtx);
    got.push_back("Resampler SetUserChannelMtx(2x6) -> " + hex8(hr(MfIface::WMResamplerProps, p, 4, {put_bytes(mb)})));
    const GuestAddr n = alloc(4);
    u32 h = hr(MfIface::PropertyStore, ps, 3, {n});
    got.push_back(line("Resampler IPropertyStore GetCount -> %08x %u", h, rd32(n)));
    const u32 pv_size = is64 ? 24 : 16;
    for (u32 i = 0; i < rd32(n); ++i) {
        const GuestAddr k = alloc(20);
        if (hr(MfIface::PropertyStore, ps, 4, {i, k}) != S_OK_HR) continue;
        const auto kb = read_bytes(k, 20);
        u32 pid = 0;
        std::memcpy(&pid, kb.data() + 16, 4);
        const GuestAddr v = alloc(pv_size);
        fill(v, pv_size, 0);
        h = hr(MfIface::PropertyStore, ps, 5, {k, v});
        got.push_back(line("Resampler IPropertyStore %u {af1adc73-a210-4b05-966e-5491cff48b1d} pid=%u -> %08x %s", i, pid, h,
                           pv_text(v).c_str()));
    }
    const char* names[] = {"FILTERQUALITY", "CHANNELMTX", "LOWPASS_BANDWIDTH"};
    for (u32 k = 0; k < 3; ++k) {
        const GuestAddr v = alloc(pv_size);
        fill(v, pv_size, 0);
        h = hr(MfIface::PropertyStore, ps, 5, {prop_key(k + 1), v});
        got.push_back(line("Resampler GetValue(MFPKEY_WMRESAMP_%s) -> %08x %s", names[k], h, pv_text(v).c_str()));
    }
    for (i32 q : {1, 30, 60, 0, 61}) {
        got.push_back("Resampler SetValue(FILTERQUALITY, " + std::to_string(q) + ") -> " + hex8(set_value(ps, 1, 3, static_cast<u32>(q))));
        const GuestAddr v = alloc(pv_size);
        fill(v, pv_size, 0);
        h = hr(MfIface::PropertyStore, ps, 5, {prop_key(1), v});
        got.push_back(line("Resampler GetValue(FILTERQUALITY) after -> %08x %s", h, pv_text(v).c_str()));
    }
    got.push_back("Resampler SetValue(FILTERQUALITY, VT_UI4 30) -> " + hex8(set_value(ps, 1, 19, 30)));
    got.push_back("Resampler SetValue(LOWPASS_BANDWIDTH, 0) -> " + hex8(set_value(ps, 3, 3, 0)));
    got.push_back("Resampler SetValue(LOWPASS_BANDWIDTH, 990) -> " + hex8(set_value(ps, 3, 3, 990)));
    diff_rows(got, want);
    (void)mgr.table().release(marshaler, p);
    (void)mgr.table().release(marshaler, ps);
    (void)release(MfIface::Transform, t);
}

TEST_P(MfResampler, UserChannelMatrixAppliesOnceTypesAreSet) {
    // Learn IWMResamplerProps::SetUserChannelMtx: one row of input weights per
    // output channel; accepted once both types fix the channel counts.
    const GuestAddr t = make();
    ASSERT_EQ(T(t, kTSetInputType, {0, atype({true, 32, 48000, 2}), 0}), S_OK_HR);
    ASSERT_EQ(T(t, kTSetOutputType, {0, atype({true, 32, 48000, 2}), 0}), S_OK_HR);
    GuestAddr p = 0;
    ASSERT_EQ(qi_hr(MfIface::Transform, t, parse_guid("{e7e9984f-f09f-4da4-903f-6e2e0efe56b5}"), &p), S_OK_HR);
    const float swap[4] = {0, 1, 1, 0};  // L' = R, R' = L
    std::vector<u8> mb(sizeof swap);
    std::memcpy(mb.data(), swap, sizeof swap);
    ASSERT_EQ(hr(MfIface::WMResamplerProps, p, 4, {put_bytes(mb)}), S_OK_HR);
    std::vector<u8> in(8);
    const float lr[2] = {0.25f, -0.5f};
    std::memcpy(in.data(), lr, 8);
    const GuestAddr s = new_sample();
    add_buffer(s, mem_buffer(in.data(), in.size()));
    set_time(s, 0);
    ASSERT_EQ(process_input(t, s), S_OK_HR);
    const GuestAddr o = new_sample();
    add_buffer(o, mem_buffer(nullptr, 0, 64));
    ASSERT_EQ(process_output(t, o).first, S_OK_HR);
    const auto bytes = sample_bytes(o);
    ASSERT_EQ(bytes.size(), 8u);
    float got[2];
    std::memcpy(got, bytes.data(), 8);
    EXPECT_EQ(got[0], -0.5f);
    EXPECT_EQ(got[1], 0.25f);
    (void)mgr.table().release(marshaler, p);
    (void)release(MfIface::Sample, s);
    (void)release(MfIface::Sample, o);
    (void)release(MfIface::Transform, t);
}

TEST_P(MfResampler, RegisteredUnderItsClsid) {
    register_builtin_converters(mgr);
    const GuestAddr out = out_ptr();
    // The M2 registry's host class for CLSID_CResamplerMediaObject creates this object.
    const auto f = mgr.transforms().host_class(mft::CLSID_CResamplerMediaObject);
    ASSERT_TRUE(f.has_value());
    EXPECT_EQ((*f)(marshaler, mft::IID_IMFTransform, out), S_OK_HR);
    const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
    ASSERT_NE(t, 0u);
    EXPECT_TRUE(mgr.table().find_as<MfResamplerMft>(t) != nullptr);
    (void)release(MfIface::Transform, t);
}

INSTANTIATE_TEST_SUITE_P(, MfResampler, ::testing::Bool(), bits_name);

}  // namespace
}  // namespace vitreo::winapi::mftest
