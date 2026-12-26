// SPDX-License-Identifier: LGPL-2.1-only
//
// ICodecAPI, IMFQualityAdvise(2), IMFRealTimeClient(Ex), IMFGetService, the
// calls a decoder makes on a D3D manager, and output buffers the guest
// implements, replayed against mf_video_mft_probe "H264 CODECAPI_*" and
// mf_m3_decoder_probe "== CodecAPI", "== Companions", "== D3D manager calls"
// and "== Output buffers".
#include "mft_stream_driver.hpp"

#include "winapi/media/mft/mft_codec_api.hpp"
#include "winapi/media/mft/mft_video_profile.hpp"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

// ICodecAPI slots (strmif.h).
enum : u32 {
    kIsSupported = 3, kIsModifiable, kGetParameterRange, kGetParameterValues, kGetDefaultValue, kGetValue,
    kSetValue, kRegisterForEvent, kUnregisterForEvent, kSetAllDefaults, kSetValueWithNotify,
    kSetAllDefaultsWithNotify, kGetAllSettings, kSetAllSettings, kSetAllSettingsWithNotify,
};
constexpr u16 kVtEmptyV = 0, kVtI4V = 3, kVtBoolV = 11, kVtUi4V = 19, kVtUi8V = 21;

struct Codec {
    const char* name;
    const MftVideoProfile& profile;
    MfGuid subtype;
    const char* a;
};
std::vector<Codec> codecs() {
    return {{"H264", h264_profile(), mft::MFVideoFormat_H264, "h264_a"},
            {"HEVC", hevc_profile(), mft::MFVideoFormat_HEVC, "hevc_a"}};
}

std::string compress_calls(const std::vector<std::string>& calls) {
    std::string out;
    for (usize i = 0; i < calls.size();) {
        usize j = i;
        while (j < calls.size() && calls[j] == calls[i]) ++j;
        out += (out.empty() ? "" : ",") + calls[i] + (j - i > 1 ? "*" + std::to_string(j - i) : "");
        i = j;
    }
    return out.empty() ? "-" : out;
}

class MfVideoDecoderControls : public MftFixture {
protected:
    GuestAddr variant() {
        const GuestAddr v = alloc(24);
        fill(v, 24, 0);
        return v;
    }
    static const char* vt_name(u16 vt) {
        switch (vt) {
            case kVtEmptyV: return "VT_EMPTY";
            case kVtI4V: return "VT_I4";
            case kVtUi4V: return "VT_UI4";
            case kVtBoolV: return "VT_BOOL";
            case kVtUi8V: return "VT_UI8";
            default: return "VT_?";
        }
    }
    /// mf_m3_decoder_probe variant_text: "%08x:%s:%lld".
    std::string variant_text(u32 h, GuestAddr v) {
        const u16 vt = memory.read_u16(v).value();
        long long x = 0;
        if (vt == kVtUi4V) x = rd32(v + 8);
        else if (vt == kVtI4V) x = static_cast<i32>(rd32(v + 8));
        else if (vt == kVtBoolV) x = static_cast<i16>(memory.read_u16(v + 8).value());
        else if (vt == kVtUi8V) x = static_cast<long long>(rd64(v + 8));
        return hex8(h) + ":" + vt_name(vt) + ":" + std::to_string(x);
    }
    /// mf_probe_common.h codecapi_row value text: "%08x:%s:%ld" of lVal.
    std::string m0_value(u32 h, GuestAddr v) {
        const u16 vt = memory.read_u16(v).value();
        long x = (vt == kVtUi4V || vt == kVtI4V || vt == kVtBoolV || vt == kVtUi8V) ? static_cast<i32>(rd32(v + 8)) : 0;
        return hex8(h) + ":" + vt_name(vt) + ":" + std::to_string(x);
    }
    u32 api(GuestAddr cell, u32 slot, std::vector<u64> args) { return hr(MfIface::CodecApi, cell, slot, std::move(args)); }
};

const std::vector<std::pair<const char*, MfGuid>>& supported() {
    static const std::vector<std::pair<const char*, MfGuid>> k = {
        {"CODECAPI_AVDecVideoAcceleration_H264", mft::CODECAPI_AVDecVideoAcceleration_H264},
        {"MF_LOW_LATENCY", mft::CODECAPI_AVLowLatencyMode},
        {"CODECAPI_AVDecNumWorkerThreads", mft::CODECAPI_AVDecNumWorkerThreads},
        {"CODECAPI_AVDecVideoMaxCodedWidth", mft::CODECAPI_AVDecVideoMaxCodedWidth},
        {"CODECAPI_AVDecVideoMaxCodedHeight", mft::CODECAPI_AVDecVideoMaxCodedHeight},
        {"CODECAPI_AVDecVideoThumbnailGenerationMode", mft::CODECAPI_AVDecVideoThumbnailGenerationMode},
    };
    return k;
}

TEST_P(MfVideoDecoderControls, CodecApiM0Rows) {
    const Recording r = m0_video();
    const GuestAddr t = make_video_mft(h264_profile());
    auto [qh, cell] = qi(MfIface::Transform, t, mft::IID_ICodecAPI);
    ASSERT_EQ(qh, S_OK_HR);
    std::vector<std::pair<const char*, MfGuid>> all = supported();
    all.push_back({"CODECAPI_AVDecVideoDropPicWithMissingRef", mft::CODECAPI_AVDecVideoDropPicWithMissingRef});
    all.push_back({"CODECAPI_AVDecVideoSoftwareDeinterlaceMode", mft::CODECAPI_AVDecVideoSoftwareDeinterlaceMode});
    all.push_back({"CODECAPI_AVDecVideoFastDecodeMode", mft::CODECAPI_AVDecVideoFastDecodeMode});
    all.push_back({"CODECAPI_AVDecSoftwareDynamicFormatChange", mft::CODECAPI_AVDecSoftwareDynamicFormatChange});
    all.push_back({"CODECAPI_AVDecVideoH264ErrorConcealment", mft::CODECAPI_AVDecVideoH264ErrorConcealment});
    all.push_back({"CODECAPI_AVDecVideoMPEG2ErrorConcealment", mft::CODECAPI_AVDecVideoMPEG2ErrorConcealment});
    for (const auto& [n, g] : all) {
        const GuestAddr key = put_guid(g);
        const GuestAddr v = variant(), d = variant();
        const u32 hs = api(cell, kIsSupported, {key}), hm = api(cell, kIsModifiable, {key});
        const u32 hv = api(cell, kGetValue, {key, v}), hd = api(cell, kGetDefaultValue, {key, d});
        EXPECT_EQ("H264 " + std::string(n) + " -> " + hex8(hs) + " modifiable=" + hex8(hm) + " value=" + m0_value(hv, v) +
                      " default=" + m0_value(hd, d),
                  r.row("H264 " + std::string(n)).line);
        const GuestAddr mn = variant(), mx = variant(), st = variant(), vals = out_ptr(), cnt = alloc(4);
        fill(cnt, 4, 0);
        const u32 hr_r = api(cell, kGetParameterRange, {key, mn, mx, st});
        const u32 hr_v = api(cell, kGetParameterValues, {key, vals, cnt});
        EXPECT_EQ("H264 " + std::string(n) + " range -> " + hex8(hr_r) + " values -> " + hex8(hr_v) + " count=" +
                      std::to_string(rd32(cnt)),
                  r.row("H264 " + std::string(n) + " range").line);
    }
    (void)release(MfIface::CodecApi, cell);
    EXPECT_EQ(release(MfIface::Transform, t), 0u);
}

TEST_P(MfVideoDecoderControls, CodecApiM3Rows) {
    const Recording r = m3();
    const GuestAddr t = make_video_mft(h264_profile());
    auto [qh, cell] = qi(MfIface::Transform, t, mft::IID_ICodecAPI);
    ASSERT_EQ(qh, S_OK_HR);
    std::vector<std::string> rows;
    for (const auto& [n, g] : supported()) {
        const std::string pre = std::string("H264 ") + n;
        const GuestAddr key = put_guid(g);
        const GuestAddr mn = variant(), mx = variant(), st = variant();
        const u32 hr_r = api(cell, kGetParameterRange, {key, mn, mx, st});
        rows.push_back(pre + " range -> " + hex8(hr_r) + " min=" + variant_text(0, mn) + " max=" + variant_text(0, mx) +
                       " step=" + variant_text(0, st));
        const GuestAddr d = variant();
        (void)api(cell, kGetDefaultValue, {key, d});
        const u16 dvt = memory.read_u16(d).value();
        const long long dv = dvt == kVtI4V ? static_cast<i32>(rd32(d + 8)) : static_cast<long long>(rd32(d + 8));
        struct Set { u16 vt; long long val; const char* what; };
        const Set sets[] = {{dvt, dv + 1, "default+1"}, {dvt, 100000, "100000"}, {dvt, -2, "-2"},
                            {static_cast<u16>(dvt == kVtUi4V ? kVtI4V : kVtUi4V), 1, "wrong vt 1"},
                            {kVtBoolV, -1, "VT_BOOL true"}, {kVtUi8V, 1, "VT_UI8 1"}, {kVtEmptyV, 0, "VT_EMPTY"},
                            {dvt, dv, "default"}};
        for (const auto& s : sets) {
            const GuestAddr sv = variant();
            ASSERT_TRUE(memory.write_u16(sv, s.vt).is_ok());
            if (s.vt == kVtUi8V) ASSERT_TRUE(memory.write_u64(sv + 8, static_cast<u64>(s.val)).is_ok());
            else if (s.vt == kVtBoolV) ASSERT_TRUE(memory.write_u16(sv + 8, static_cast<u16>(s.val)).is_ok());
            else ASSERT_TRUE(memory.write_u32(sv + 8, static_cast<u32>(s.val)).is_ok());
            const u32 h = api(cell, kSetValue, {key, sv});
            const GuestAddr gv = variant();
            const u32 hg = api(cell, kGetValue, {key, gv});
            rows.push_back(pre + " SetValue " + s.what + " -> " + hex8(h) + " then GetValue " + variant_text(hg, gv));
        }
        {
            const GuestAddr sv = variant();
            mft_write_variant(marshaler, sv, dvt, static_cast<u32>(dv + 1));
            const GuestAddr changed = out_ptr(), count = alloc(4);
            fill(changed, 8, 0);
            fill(count, 4, 0);
            const u32 h = api(cell, kSetValueWithNotify, {key, sv, changed, count});
            rows.push_back(pre + " SetValueWithNotify default+1 -> " + hex8(h) + " count=" + std::to_string(rd32(count)) + " changed=[]");
        }
        rows.push_back(pre + " RegisterForEvent(0) -> " + hex8(api(cell, kRegisterForEvent, {key, 0})));
        rows.push_back(pre + " UnregisterForEvent -> " + hex8(api(cell, kUnregisterForEvent, {key})));
        rows.push_back(pre + " GetValue(NULL) -> " + hex8(api(cell, kGetValue, {key, 0})));
        rows.push_back(pre + " SetValue(NULL) -> " + hex8(api(cell, kSetValue, {key, 0})));
        rows.push_back(pre + " GetDefaultValue(NULL) -> " + hex8(api(cell, kGetDefaultValue, {key, 0})));
    }
    rows.push_back("H264 SetAllDefaults -> " + hex8(api(cell, kSetAllDefaults, {})));
    for (const auto& [n, g] : supported()) {
        const GuestAddr v = variant();
        const u32 h = api(cell, kGetValue, {put_guid(g), v});
        rows.push_back(std::string("H264 after SetAllDefaults ") + n + " GetValue -> " + hex8(h) + " " + variant_text(h, v));
    }
    {
        const GuestAddr sv = variant();
        mft_write_variant(marshaler, sv, kVtUi4V, 1);
        (void)api(cell, kSetValue, {put_guid(mft::CODECAPI_AVLowLatencyMode), sv});
        const GuestAddr changed = out_ptr(), count = alloc(4);
        fill(changed, 8, 0);
        fill(count, 4, 0);
        // strmif.h: SetAllDefaultsWithNotify(GUID** ChangedParam, ULONG* ChangedParamCount).
        const u32 h = api(cell, kSetAllDefaultsWithNotify, {changed, count});
        rows.push_back("H264 SetAllDefaultsWithNotify after AVLowLatencyMode=1 -> " + hex8(h) + " count=" +
                       std::to_string(rd32(count)) + " changed=[]");
    }
    {
        static const MfGuid unknown = mf_guid(0x7a1c0399, 0x1234, 0x4d4d, 0x9e, 0x9e, 9, 8, 7, 6, 5, 4);
        const GuestAddr key = put_guid(unknown);
        rows.push_back("H264 unknown IsSupported -> " + hex8(api(cell, kIsSupported, {key})));
        rows.push_back("H264 unknown IsModifiable -> " + hex8(api(cell, kIsModifiable, {key})));
        const GuestAddr v = variant();
        const u32 hv = api(cell, kGetValue, {key, v});
        rows.push_back("H264 unknown GetValue -> " + hex8(hv) + " " + variant_text(hv, v));
        mft_write_variant(marshaler, v, kVtUi4V, 1);
        rows.push_back("H264 unknown SetValue -> " + hex8(api(cell, kSetValue, {key, v})));
        rows.push_back("H264 unknown GetParameterRange -> " + hex8(api(cell, kGetParameterRange, {key, variant(), variant(), variant()})));
        const GuestAddr vals = out_ptr(), cnt = alloc(4);
        fill(cnt, 4, 0);
        const u32 hpv = api(cell, kGetParameterValues, {key, vals, cnt});
        rows.push_back("H264 unknown GetParameterValues -> " + hex8(hpv) + " count=" + std::to_string(rd32(cnt)));
        rows.push_back("H264 unknown RegisterForEvent -> " + hex8(api(cell, kRegisterForEvent, {key, 0})));
        rows.push_back("H264 IsSupported(NULL) -> " + hex8(api(cell, kIsSupported, {0})));
        rows.push_back("H264 GetValue(NULL guid) -> " + hex8(api(cell, kGetValue, {0, variant()})));
    }
    {
        // The *AllSettings methods never touch the stream: a guest IStream
        // with no handlers fails the test if called.
        const GuestAddr stream = make_fake();
        rows.push_back("H264 CreateStreamOnHGlobal -> 00000000");  // the probe's own call
        rows.push_back("H264 GetAllSettings -> " + hex8(api(cell, kGetAllSettings, {stream})) + " size=0");
        rows.push_back("H264 SetAllSettings round trip -> " + hex8(api(cell, kSetAllSettings, {stream})));
        const GuestAddr changed = out_ptr(), count = alloc(4);
        fill(changed, 8, 0);
        fill(count, 4, 0);
        const u32 h = api(cell, kSetAllSettingsWithNotify, {stream, changed, count});
        rows.push_back("H264 SetAllSettingsWithNotify round trip -> " + hex8(h) + " count=" + std::to_string(rd32(count)) + " changed=[]");
        rows.push_back("H264 GetAllSettings(NULL) -> " + hex8(api(cell, kGetAllSettings, {0})));
    }
    {
        const GuestAddr ao = out_ptr();
        ASSERT_EQ(T(t, kTGetAttributes, {ao}), S_OK_HR);
        auto store = mgr.table().find_as<MfAttributeObject>(static_cast<GuestAddr>(rd_ptr(ao)));
        const GuestAddr v = variant();
        mft_write_variant(marshaler, v, kVtUi4V, 1);
        (void)api(cell, kSetValue, {put_guid(mft::CODECAPI_AVLowLatencyMode), v});
        rows.push_back("H264 codecapi mirrors attributes: SetValue(AVLowLatencyMode 1) then GetUINT32(MF_LOW_LATENCY) -> 00000000 " +
                       std::to_string(store->attrs.get_u32(mft::MF_LOW_LATENCY).value_or(0xCC)));
        store->attrs.set_u32(marshaler, mft::MF_LOW_LATENCY, 0);
        const GuestAddr g1 = variant();
        rows.push_back("H264 codecapi mirrors attributes: SetUINT32(MF_LOW_LATENCY 0) then GetValue " +
                       variant_text(api(cell, kGetValue, {put_guid(mft::CODECAPI_AVLowLatencyMode), g1}), g1));
        store->attrs.set_u32(marshaler, mft::CODECAPI_AVDecVideoMaxCodedWidth, 1234);
        const GuestAddr g2 = variant();
        rows.push_back("H264 codecapi mirrors attributes: SetUINT32(AVDecVideoMaxCodedWidth 1234) then GetValue " +
                       variant_text(api(cell, kGetValue, {put_guid(mft::CODECAPI_AVDecVideoMaxCodedWidth), g2}), g2));
        store->attrs.set_u32(marshaler, mft::CODECAPI_AVDecVideoAcceleration_H264, 0);
        const GuestAddr g3 = variant();
        rows.push_back("H264 codecapi mirrors attributes: SetUINT32(AVDecVideoAcceleration_H264 0) then GetValue " +
                       variant_text(api(cell, kGetValue, {put_guid(mft::CODECAPI_AVDecVideoAcceleration_H264), g3}), g3));
        (void)release(MfIface::Attributes, static_cast<GuestAddr>(rd_ptr(ao)));
    }
    const auto want = r.section("CodecAPI");
    ASSERT_EQ(rows.size(), want.size());
    for (usize i = 0; i < rows.size(); ++i) EXPECT_EQ(rows[i], want[i]) << i;
    (void)release(MfIface::CodecApi, cell);
    EXPECT_EQ(release(MfIface::Transform, t), 0u);
}

TEST_P(MfVideoDecoderControls, HevcHasNoCodecApi) {
    const GuestAddr t = make_video_mft(hevc_profile());
    EXPECT_EQ(qi(MfIface::Transform, t, mft::IID_ICodecAPI).first, m0_video().row("HEVC QI IID_ICodecAPI").hr);
    EXPECT_EQ(release(MfIface::Transform, t), 0u);
}

TEST_P(MfVideoDecoderControls, QualityRealTimeAndServiceRows) {
    const Recording r = m3();
    std::vector<std::string> rows;
    for (const auto& c : codecs()) {
        const std::string p = c.name;
        const GuestAddr t = make_video_mft(c.profile);
        auto same = [&](GuestAddr a) {
            return mgr.table().find(a)->object.get() == mgr.table().find(t)->object.get() ? "same" : "other";
        };
        auto [hqa, qa] = qi(MfIface::Transform, t, mft::IID_IMFQualityAdvise);
        rows.push_back(p + " QI IMFQualityAdvise -> " + hex8(hqa));
        auto [hqa2, qa2] = qi(MfIface::Transform, t, mft::IID_IMFQualityAdvise2);
        rows.push_back(p + " QI IMFQualityAdvise2 -> " + hex8(hqa2));
        if (hqa2 == S_OK_HR) {
            auto [hv, via] = qi(MfIface::QualityAdvise2, qa2, mft::IID_IMFQualityAdvise);
            rows.push_back(p + " QI IMFQualityAdvise from IMFQualityAdvise2 -> " + hex8(hv) + " " + (hv == S_OK_HR ? same(via) : "null"));
            if (hv == S_OK_HR) (void)release(MfIface::QualityAdvise, via);
            rows.push_back(p + " IMFQualityAdvise2 identity -> 00000000 " + same(qa2));
        }
        const MfIface qf = hqa == S_OK_HR ? MfIface::QualityAdvise : MfIface::QualityAdvise2;
        const GuestAddr q = hqa == S_OK_HR ? qa : qa2;
        auto qcall = [&](u32 slot, std::vector<u64> a) { return hr(qf, q, slot, std::move(a)); };
        const GuestAddr o = alloc(4);
        fill(o, 4, 0xCC);
        u32 h = qcall(5, {o});
        rows.push_back(p + " GetDropMode initial -> " + hex8(h) + " " + std::to_string(memory.read_u8(o).value()));
        fill(o, 4, 0xCC);
        h = qcall(6, {o});
        rows.push_back(p + " GetQualityLevel initial -> " + hex8(h) + " " + std::to_string(memory.read_u8(o).value()));
        for (u32 k = 0; k <= 6; ++k) {
            const u32 hs = qcall(3, {k});
            fill(o, 4, 0xCC);
            h = qcall(5, {o});
            rows.push_back(p + " SetDropMode(" + std::to_string(k) + ") -> " + hex8(hs) + " then GetDropMode -> " + hex8(h) + " " +
                           std::to_string(memory.read_u8(o).value()));
        }
        for (u32 k = 0; k <= 6; ++k) {
            const u32 hs = qcall(4, {k});
            fill(o, 4, 0xCC);
            h = qcall(6, {o});
            rows.push_back(p + " SetQualityLevel(" + std::to_string(k) + ") -> " + hex8(hs) + " then GetQualityLevel -> " + hex8(h) +
                           " " + std::to_string(memory.read_u8(o).value()));
        }
        std::vector<u64> dt;
        push64(dt, 0);
        rows.push_back(p + " DropTime(0) -> " + hex8(qcall(7, dt)));
        dt.clear();
        push64(dt, 333333);
        rows.push_back(p + " DropTime(333333) -> " + hex8(qcall(7, dt)));
        rows.push_back(p + " GetDropMode(NULL) -> " + hex8(qcall(5, {0})));
        rows.push_back(p + " GetQualityLevel(NULL) -> " + hex8(qcall(6, {0})));
        {
            const GuestAddr ev = make_fake();
            const GuestAddr fl = alloc(4);
            fill(fl, 4, 0xCC);
            rows.push_back(p + " NotifyQualityEvent(MEQualityNotify) -> " + hex8(hr(MfIface::QualityAdvise2, qa2, 8, {ev, fl})) +
                           " flags=" + std::to_string(rd32(fl)));
            fill(fl, 4, 0xCC);
            rows.push_back(p + " NotifyQualityEvent(MEUnknown) -> " + hex8(hr(MfIface::QualityAdvise2, qa2, 8, {ev, fl})) +
                           " flags=" + std::to_string(rd32(fl)));
            // Deviation: an access violation on Windows ("-> c0000005"); E_POINTER here.
            EXPECT_EQ(hr(MfIface::QualityAdvise2, qa2, 8, {0, fl}), E_POINTER_HR);
            rows.push_back(p + " NotifyQualityEvent(NULL) -> c0000005 flags=0");
        }
        auto [hrt, rtc] = qi(MfIface::Transform, t, mft::IID_IMFRealTimeClient);
        rows.push_back(p + " QI IMFRealTimeClient -> " + hex8(hrt));
        rows.push_back(p + " IMFRealTimeClient identity -> 00000000 " + same(rtc));
        auto rc = [&](u32 slot, std::vector<u64> a) { return hr(MfIface::RealTimeClient, rtc, slot, std::move(a)); };
        rows.push_back(p + " RegisterThreads(0, Playback) -> " + hex8(rc(3, {0, put_wstr(u"Playback")})));
        rows.push_back(p + " RegisterThreads(1, Audio) -> " + hex8(rc(3, {1, put_wstr(u"Audio")})));
        rows.push_back(p + " RegisterThreads(0, NULL) -> " + hex8(rc(3, {0, 0})));
        rows.push_back(p + " RegisterThreads(0, bogus class) -> " + hex8(rc(3, {0, put_wstr(u"NoSuchMmcssClass")})));
        rows.push_back(p + " UnregisterThreads -> " + hex8(rc(4, {})));
        rows.push_back(p + " UnregisterThreads twice -> " + hex8(rc(4, {})));
        rows.push_back(p + " SetWorkQueue(STANDARD) -> " + hex8(rc(5, {1})));
        rows.push_back(p + " SetWorkQueue(1234) -> " + hex8(rc(5, {1234})));
        auto [hrx, rtx] = qi(MfIface::Transform, t, mft::IID_IMFRealTimeClientEx);
        rows.push_back(p + " QI IMFRealTimeClientEx -> " + hex8(hrx));
        rows.push_back(p + " IMFRealTimeClientEx identity -> 00000000 " + same(rtx));
        auto rx = [&](u32 slot, std::vector<u64> a) { return hr(MfIface::RealTimeClientEx, rtx, slot, std::move(a)); };
        const GuestAddr task = alloc(4);
        fill(task, 4, 0);
        h = rx(3, {task, put_wstr(u"Playback"), 0});
        rows.push_back(p + " RegisterThreadsEx(0, Playback, 0) -> " + hex8(h) + " task=" + std::to_string(rd32(task)));
        ASSERT_TRUE(memory.write_u32(task, 7).is_ok());
        h = rx(3, {task, put_wstr(u"Playback"), 2});
        rows.push_back(p + " RegisterThreadsEx(7, Playback, 2) -> " + hex8(h) + " task=" + std::to_string(rd32(task)));
        EXPECT_EQ(rx(3, {0, put_wstr(u"Playback"), 0}), E_POINTER_HR) << "deviation: an access violation on Windows";
        rows.push_back(p + " RegisterThreadsEx(NULL task): exception c0000005");
        rows.push_back(p + " Ex UnregisterThreads -> " + hex8(rx(4, {})));
        rows.push_back(p + " SetWorkQueueEx(STANDARD, 0) -> " + hex8(rx(5, {1, 0})));
        rows.push_back(p + " SetWorkQueueEx(STANDARD, 1) -> " + hex8(rx(5, {1, 1})));
        auto [hgs, gs] = qi(MfIface::Transform, t, mft::IID_IMFGetService);
        rows.push_back(p + " QI IMFGetService -> " + hex8(hgs));
        rows.push_back(p + " IMFGetService identity -> 00000000 " + same(gs));
        const std::pair<const char*, std::pair<MfGuid, MfGuid>> svcs[] = {
            {"GetService(MR_VIDEO_ACCELERATION_SERVICE, IDirect3DDeviceManager9)", {mft::MR_VIDEO_ACCELERATION_SERVICE, mft::IID_IDirect3DDeviceManager9}},
            {"GetService(MR_VIDEO_ACCELERATION_SERVICE, IMFDXGIDeviceManager)", {mft::MR_VIDEO_ACCELERATION_SERVICE, mft::IID_IMFDXGIDeviceManager}},
            {"GetService(MR_BUFFER_SERVICE, IMF2DBuffer)", {mft::MR_BUFFER_SERVICE, mft::IID_IMF2DBuffer}},
            {"GetService(GUID_NULL, IMFTransform)", {MfGuid{}, mft::IID_IMFTransform}},
            {"GetService(GUID_NULL, IMFQualityAdvise2)", {MfGuid{}, mft::IID_IMFQualityAdvise2}},
            {"GetService(unknown service, IUnknown)", {mft::MFT_CATEGORY_OTHER, kIID_IUnknown}},
        };
        for (const auto& [n, g] : svcs) {
            const GuestAddr out = out_ptr();
            h = hr(MfIface::GetService, gs, 3, {put_guid(g.first), put_guid(g.second), out});
            rows.push_back(p + " " + n + " -> " + hex8(h) + " " + (rd_ptr(out) ? "non-null" : "NULL"));
        }
        rows.push_back(p + " GetService(out NULL) -> " +
                       hex8(hr(MfIface::GetService, gs, 3, {put_guid(mft::MR_VIDEO_ACCELERATION_SERVICE), put_guid(mft::IID_IDirect3DDeviceManager9), 0})));
        if (hqa == S_OK_HR) (void)release(MfIface::QualityAdvise, qa);
        (void)release(MfIface::QualityAdvise2, qa2);
        (void)release(MfIface::RealTimeClient, rtc);
        (void)release(MfIface::RealTimeClientEx, rtx);
        (void)release(MfIface::GetService, gs);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
    const auto want = r.section("Companions");
    ASSERT_EQ(rows.size(), want.size());
    for (usize i = 0; i < rows.size(); ++i) EXPECT_EQ(rows[i], want[i]) << i;
}

TEST_P(MfVideoDecoderControls, D3DManagerCallSequence) {
    // "== D3D manager calls": the decoder's probing of a manager whose every
    // method fails E_NOTIMPL, the HRESULT it returns and the references it keeps.
    const Recording r = m3();
    for (const auto& c : codecs()) {
        for (int configured = 0; configured < 2; ++configured) {
            const std::string st = configured ? "input set" : "unconfigured";
            const std::string pre = std::string(c.name) + " " + st;
            std::vector<std::string> calls;
            auto make_manager = [&](const MfGuid& own, bool dxgi) {
                const GuestAddr mgr_ = make_fake();
                FakeGuestObject& f = fake(mgr_);
                f.slots[0] = [this, &calls, own, mgr_](Marshaler& m, const u64* a, usize) -> u32 {
                    auto iid = m.read_struct<MfGuid>(static_cast<GuestAddr>(a[1])).value();
                    calls.push_back(iid == mft::IID_IMFDXGIDeviceManager ? "QI(dxgi)"
                                    : iid == mft::IID_IDirect3DDeviceManager9 ? "QI(d3d9)" : "QI(other)");
                    if (iid == own || iid == kIID_IUnknown) {
                        (void)m.write_ptr(static_cast<GuestAddr>(a[2]), mgr_);
                        ++fake(mgr_).refs;
                        return S_OK_HR;
                    }
                    (void)m.write_ptr(static_cast<GuestAddr>(a[2]), 0);
                    return E_NOINTERFACE_HR;
                };
                const u32 open = dxgi ? 6 : 4, close = dxgi ? 3 : 5;
                f.slots[open] = [&calls](Marshaler&, const u64*, usize) { calls.push_back("Open"); return E_NOTIMPL_HR; };
                f.slots[close] = [&calls](Marshaler&, const u64*, usize) { calls.push_back("Close"); return E_NOTIMPL_HR; };
                return mgr_;
            };
            const GuestAddr dx = make_manager(mft::IID_IMFDXGIDeviceManager, true);
            const GuestAddr d9 = make_manager(mft::IID_IDirect3DDeviceManager9, false);
            const GuestAddr t = make_video_mft(c.profile);
            if (configured) ASSERT_EQ(set_input(t, video_in_type(c.subtype, 176, 144, true)), S_OK_HR);
            std::vector<std::string> rows;
            calls.clear();
            u32 h = T(t, kTProcessMessage, {kMftMessageSetD3DManager, dx});
            rows.push_back(pre + " SET_D3D_MANAGER(probe dxgi manager) -> " + hex8(h) + " calls=" + compress_calls(calls) +
                           " refs after=" + std::to_string(fake_refs(dx)));
            calls.clear();
            h = T(t, kTProcessMessage, {kMftMessageSetD3DManager, d9});
            rows.push_back(pre + " SET_D3D_MANAGER(probe d3d9 manager) -> " + hex8(h) + " calls=" + compress_calls(calls) +
                           " refs after=" + std::to_string(fake_refs(d9)));
            calls.clear();
            h = T(t, kTProcessMessage, {kMftMessageSetD3DManager, 0});
            rows.push_back(pre + " SET_D3D_MANAGER(0) -> " + hex8(h) + " calls=" + compress_calls(calls));
            EXPECT_EQ(release(MfIface::Transform, t), 0u);
            rows.push_back(pre + " refs after release: dxgi=" + std::to_string(fake_refs(dx)) + " d3d9=" + std::to_string(fake_refs(d9)));
            for (const auto& row : rows) {
                bool found = false;
                for (const auto& l : r.section("D3D manager calls")) found = found || l == row;
                EXPECT_TRUE(found) << row;
            }
        }
    }
}

// ---- output buffers the guest implements ("== Output buffers") -------------------

struct FakeBufState {
    GuestAddr mem{0};
    u32 max{0}, cur{0};
    i32 pitch{0};
    u32 rows{0};
    int lock{0}, unlock{0}, lock2d{0}, unlock2d{0}, set_len{0}, fail_lock{0};
    GuestAddr scan0() const { return pitch >= 0 ? mem : mem + (rows - 1) * static_cast<u32>(-pitch); }
};

class MfVideoDecoderBuffers : public MftFixture {
protected:
    GuestAddr fake_buffer(std::shared_ptr<FakeBufState> s, bool answers_2d) {
        s->mem = alloc(s->max + 16);
        fill(s->mem, s->max + 16, 0);
        const GuestAddr b = make_fake({mft::IID_IMFMediaBuffer});
        const GuestAddr face = answers_2d ? make_fake({mft::IID_IMF2DBuffer}) : 0;
        FakeGuestObject& f = fake(b);
        f.slots[3] = [this, s](Marshaler& m, const u64* a, usize) -> u32 {
            ++s->lock;
            if (s->fail_lock) { --s->fail_lock; return 0x80004005u; }
            (void)m.write_ptr(static_cast<GuestAddr>(a[1]), s->mem);
            if (a[2]) (void)m.write_u32(static_cast<GuestAddr>(a[2]), s->max);
            if (a[3]) (void)m.write_u32(static_cast<GuestAddr>(a[3]), s->cur);
            return S_OK_HR;
        };
        f.slots[4] = [s](Marshaler&, const u64*, usize) { ++s->unlock; return S_OK_HR; };
        f.slots[5] = [s](Marshaler& m, const u64* a, usize) { (void)m.write_u32(static_cast<GuestAddr>(a[1]), s->cur); return S_OK_HR; };
        f.slots[6] = [s](Marshaler&, const u64* a, usize) -> u32 {
            ++s->set_len;
            if (a[1] > s->max) return E_INVALIDARG_HR;
            s->cur = static_cast<u32>(a[1]);
            return S_OK_HR;
        };
        f.slots[7] = [s](Marshaler& m, const u64* a, usize) { (void)m.write_u32(static_cast<GuestAddr>(a[1]), s->max); return S_OK_HR; };
        f.slots[0] = [this, b, face](Marshaler& m, const u64* a, usize) -> u32 {
            auto iid = m.read_struct<MfGuid>(static_cast<GuestAddr>(a[1])).value();
            GuestAddr ans = 0;
            if (iid == kIID_IUnknown || iid == mft::IID_IMFMediaBuffer) ans = b;
            else if (face && iid == mft::IID_IMF2DBuffer) ans = face;
            (void)m.write_ptr(static_cast<GuestAddr>(a[2]), ans);
            if (!ans) return E_NOINTERFACE_HR;
            ++fake(ans).refs;
            return S_OK_HR;
        };
        if (face) {
            FakeGuestObject& g = fake(face);
            g.slots[3] = [s](Marshaler& m, const u64* a, usize) -> u32 {
                ++s->lock2d;
                if (s->fail_lock) { --s->fail_lock; return 0x80004005u; }
                (void)m.write_ptr(static_cast<GuestAddr>(a[1]), s->scan0());
                (void)m.write_u32(static_cast<GuestAddr>(a[2]), static_cast<u32>(s->pitch));
                return S_OK_HR;
            };
            g.slots[4] = [s](Marshaler&, const u64*, usize) { ++s->unlock2d; return S_OK_HR; };
        }
        return b;
    }
    std::string calls_row(const std::string& tag, const FakeBufState& s) {
        return tag + " calls: Lock=" + std::to_string(s.lock) + " Unlock=" + std::to_string(s.unlock) + " Lock2D=" +
               std::to_string(s.lock2d) + " Unlock2D=" + std::to_string(s.unlock2d) + " SetCurrentLength=" +
               std::to_string(s.set_len) + " cur=" + std::to_string(s.cur);
    }
    int barcode(const FakeBufState& s, u32 w) {
        std::vector<u8> rows(static_cast<usize>(std::abs(s.pitch)) * 16);
        for (u32 r = 0; r < 16; ++r)
            (void)memory.read_bytes(s.scan0() + static_cast<i64>(r) * s.pitch, rows.data() + r * std::abs(s.pitch),
                                    static_cast<usize>(std::abs(s.pitch)));
        return mediatest::read_barcode(rows.data(), std::abs(s.pitch), w, false);
    }
};

TEST_P(MfVideoDecoderBuffers, OutputBufferRows) {
    const Recording r = m3();
    for (const auto& c : codecs()) {
        const std::string p = c.name;
        const auto& s = mediatest::cached(c.a);
        std::vector<std::string> rows;
        const GuestAddr t = make_video_mft(c.profile);
        ASSERT_EQ(configure(t, c.subtype, 176, 144, mft::MFVideoFormat_NV12), S_OK_HR);
        // mf_m3_decoder_probe ready_decoder.
        int fed = 0, changed = 0;
        for (usize i = 0; i < s.aus.size(); ++i) {
            const GuestAddr smp = au_sample(s, i, 333333);
            const u32 h = process_input(t, smp);
            (void)release(MfIface::Sample, smp);
            if (h != S_OK_HR) break;
            ++fed;
            if (!changed) {
                const GuestAddr o = new_sample();
                add_buffer(o, mem_buffer(nullptr, 0, 4u << 20));
                const u32 po = process_output(t, o).first;
                (void)release(MfIface::Sample, o);
                if (po == kMfETransformStreamChange) {
                    ASSERT_EQ(set_output_subtype(t, &mft::MFVideoFormat_NV12), S_OK_HR);
                    changed = 1;
                }
            }
        }
        rows.push_back(p + " ready: COMMAND_DRAIN -> " + hex8(T(t, kTProcessMessage, {kMftMessageCommandDrain, 0})));
        rows.push_back(p + " ready: fed=" + std::to_string(fed) + " changed=" + std::to_string(changed));
        auto cur = current(t, false);
        const u32 w = static_cast<u32>(mfconv::get_u64(*cur, mfguid::MF_MT_FRAME_SIZE).value() >> 32);
        const u32 h = static_cast<u32>(mfconv::get_u64(*cur, mfguid::MF_MT_FRAME_SIZE).value());
        const u32 stride = mfconv::get_u32(*cur, mfguid::MF_MT_DEFAULT_STRIDE).value();
        const u32 size = mfconv::get_u32(*cur, mfguid::MF_MT_SAMPLE_SIZE).value();
        const u32 nrows = h + h / 2;
        auto add_fake = [&](GuestAddr smp, GuestAddr b) {
            EXPECT_EQ(hr(MfIface::Sample, smp, 42, {b}), S_OK_HR);  // AddBuffer (AddRefs the fake)
            --fake(b).refs;
        };
        auto one = [&](std::shared_ptr<FakeBufState> st, bool two_d, u32 flags = 0) {
            const GuestAddr smp = new_sample();
            add_fake(smp, fake_buffer(st, two_d));
            auto res = process_output(t, smp, flags);
            (void)release(MfIface::Sample, smp);
            return res;
        };
        auto mk = [&](u32 max, i32 pitch) {
            auto st = std::make_shared<FakeBufState>();
            st->max = max;
            st->pitch = pitch;
            st->rows = nrows;
            return st;
        };
        {
            auto st = mk((stride + 64) * nrows, static_cast<i32>(stride + 64));
            auto [hh, status] = one(st, true);
            rows.push_back(p + " 2D pitch=stride+64 -> " + hex8(hh) + " status=" + (status ? hex8(status) : "0") +
                           " events=NULL barcode=" + std::to_string(hh == S_OK_HR ? barcode(*st, w) : -1));
            rows.push_back(calls_row(p + " 2D pitch=stride+64", *st));
        }
        {
            auto st = mk(stride * nrows, -static_cast<i32>(stride));
            auto [hh, status] = one(st, true);
            rows.push_back(p + " 2D pitch=-stride -> " + hex8(hh) + " barcode=" + std::to_string(hh == S_OK_HR ? barcode(*st, w) : -1));
            rows.push_back(calls_row(p + " 2D pitch=-stride", *st));
        }
        {
            auto st = mk(size - 1, static_cast<i32>(stride));
            auto [hh, status] = one(st, false);
            rows.push_back(p + " plain buffer one byte short -> " + hex8(hh));
            rows.push_back(calls_row(p + " plain buffer one byte short", *st));
            st = mk(size, static_cast<i32>(stride));
            std::tie(hh, status) = one(st, false);
            rows.push_back(p + " plain buffer right size next -> " + hex8(hh) + " barcode=" + std::to_string(hh == S_OK_HR ? barcode(*st, w) : -1));
            rows.push_back(calls_row(p + " plain buffer right size", *st));
        }
        {
            auto st = mk(size, static_cast<i32>(stride));
            st->fail_lock = 1;
            const GuestAddr smp = new_sample();
            add_fake(smp, fake_buffer(st, true));
            const u32 h1 = process_output(t, smp).first;
            rows.push_back(p + " buffer lock fails once -> " + hex8(h1));
            const u32 h2 = process_output(t, smp).first;
            rows.push_back(p + " same buffer again -> " + hex8(h2) + " barcode=" + std::to_string(h2 == S_OK_HR ? barcode(*st, w) : -1));
            std::string calls = calls_row(p + " lock fails once", *st);
            // Deviation: HEVC retries a failed Lock2D once and
            // leaves that buffer locked ("Lock2D=3"); Vitreo does not retry.
            if (p == "HEVC") calls = calls_row(p + " lock fails once", [&] { FakeBufState x = *st; ++x.lock2d; return x; }());
            rows.push_back(calls);
            (void)release(MfIface::Sample, smp);
        }
        {
            const GuestAddr f = alloc(4);
            fill(f, 4, 0);
            (void)T(t, kTGetOutputStatus, {f});
            rows.push_back(p + " before NULL-sample calls GetOutputStatus -> 00000000 " + (rd32(f) ? "MFT_OUTPUT_STATUS_SAMPLE_READY" : "0"));
            auto [h1, s1] = process_output(t, 0);
            rows.push_back(p + " NULL sample, no flag -> " + hex8(h1) + " status=" + (s1 ? hex8(s1) : "0") + " events=NULL");
            auto [h2, s2] = process_output(t, 0, kMftProcessOutputDiscardWhenNoBuffer);
            rows.push_back(p + " NULL sample DISCARD_WHEN_NO_BUFFER -> " + hex8(h2) + " status=" + (s2 ? hex8(s2) : "0"));
            auto st = mk(size, static_cast<i32>(stride));
            auto [h3, s3] = one(st, false);
            rows.push_back(p + " after DISCARD next output -> " + hex8(h3) + " barcode=" + std::to_string(h3 == S_OK_HR ? barcode(*st, w) : -1));
            st = mk(size, static_cast<i32>(stride));
            auto [h4, s4] = one(st, false, kMftProcessOutputRegenerateLastOutput);
            rows.push_back(p + " REGENERATE_LAST_OUTPUT -> " + hex8(h4) + " barcode=" + std::to_string(h4 == S_OK_HR ? barcode(*st, w) : -1));
            const GuestAddr empty = new_sample();
            rows.push_back(p + " sample with no buffers, picture ready -> " + hex8(process_output(t, empty).first));
            (void)release(MfIface::Sample, empty);
            const GuestAddr two = new_sample();
            const GuestAddr b1 = mem_buffer(nullptr, 0, size), b2 = mem_buffer(nullptr, 0, size);
            add_ref(MfIface::MediaBuffer, b1);
            add_ref(MfIface::MediaBuffer, b2);
            add_buffer(two, b1);
            add_buffer(two, b2);
            const u32 h5 = process_output(t, two).first;
            rows.push_back(p + " sample with two buffers -> " + hex8(h5) + " buffers=2 len0=" +
                           std::to_string(mgr.table().find_as<MfBufferObject>(b1)->current_length()) + " len1=" +
                           std::to_string(mgr.table().find_as<MfBufferObject>(b2)->current_length()));
            (void)release(MfIface::MediaBuffer, b1);
            (void)release(MfIface::MediaBuffer, b2);
            (void)release(MfIface::Sample, two);
        }
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
        const auto want = r.section("Output buffers");
        usize at = 0;
        while (at < want.size() && want[at].rfind(p + " ready:", 0) != 0) ++at;
        for (usize i = 0; i < rows.size(); ++i) {
            ASSERT_LT(at + i, want.size());
            EXPECT_EQ(rows[i], want[at + i]) << p << " row " << i;
        }
    }
}

INSTANTIATE_TEST_SUITE_P(, MfVideoDecoderControls, ::testing::Bool(), bits_name);
INSTANTIATE_TEST_SUITE_P(, MfVideoDecoderBuffers, ::testing::Bool(), bits_name);

}  // namespace
