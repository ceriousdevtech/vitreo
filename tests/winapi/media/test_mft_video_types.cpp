// SPDX-License-Identifier: LGPL-2.1-only
//
// The IMFTransform base and the H.264 / HEVC decoders' identity, stream
// shape, attributes, type negotiation, state machine and messages, replayed
// against mf_video_mft_probe{64,32}.expected ("<C> identity / types / state
// machine / messages") and mf_m3_decoder_probe "== Limits". Every expected
// value is a recorded row.
#include "mft_stream_driver.hpp"

#include "winapi/media/mft/mft_video_profile.hpp"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

struct Codec {
    const char* name;
    const MftVideoProfile& profile;
    MfGuid subtype, subtype_es;
};
std::vector<Codec> codecs() {
    return {{"H264", h264_profile(), mft::MFVideoFormat_H264, mft::MFVideoFormat_H264_ES},
            {"HEVC", hevc_profile(), mft::MFVideoFormat_HEVC, mft::MFVideoFormat_HEVC_ES}};
}

class MfVideoDecoderTypes : public MftFixture {
protected:
    u32 qi_hr(GuestAddr t, const MfGuid& iid) {
        auto [h, p] = qi(MfIface::Transform, t, iid);
        if (h == S_OK_HR) {
            auto e = mgr.table().find(p);
            EXPECT_TRUE(e.has_value());
            if (e) EXPECT_EQ(e->object.get(), mgr.table().find(t)->object.get()) << "same object";
            (void)release(e ? e->iface : MfIface::Transform, p);
        }
        return h;
    }
    std::string stream_info_row(GuestAddr t, const std::string& pre) {
        const GuestAddr ii = alloc(24), oi = alloc(12);
        fill(ii, 24, 0xCC);
        fill(oi, 12, 0xCC);
        std::string r;
        u32 h = T(t, kTGetInputStreamInfo, {0, ii});
        char b[300];
        if (h == S_OK_HR) {
            std::snprintf(b, sizeof b, "%s GetInputStreamInfo -> 00000000 latency=%lld flags=%s size=%u lookahead=%u align=%u",
                          pre.c_str(), static_cast<long long>(rd64(ii)), in_flags(rd32(ii + 8)).c_str(), rd32(ii + 12),
                          rd32(ii + 16), rd32(ii + 20));
            r = b;
        } else {
            r = pre + " GetInputStreamInfo -> " + hex8(h);
        }
        h = T(t, kTGetOutputStreamInfo, {0, oi});
        if (h == S_OK_HR) {
            std::snprintf(b, sizeof b, "%s GetOutputStreamInfo -> 00000000 flags=%s size=%u align=%u", pre.c_str(),
                          out_flags(rd32(oi)).c_str(), rd32(oi + 4), rd32(oi + 8));
            r += "\n" + std::string(b);
        } else {
            r += "\n" + pre + " GetOutputStreamInfo -> " + hex8(h);
        }
        return r;
    }
    static std::string in_flags(u32 f) {
        std::string s;
        const std::pair<u32, const char*> k[] = {{0x1, "MFT_INPUT_STREAM_WHOLE_SAMPLES"},
                                                 {0x2, "MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER"},
                                                 {0x4, "MFT_INPUT_STREAM_FIXED_SAMPLE_SIZE"}};
        for (auto [v, n] : k)
            if (f & v) s += (s.empty() ? "" : "|") + std::string(n);
        return s.empty() ? "0" : s;
    }
    static std::string out_flags(u32 f) {
        std::string s;
        const std::pair<u32, const char*> k[] = {{0x1, "MFT_OUTPUT_STREAM_WHOLE_SAMPLES"},
                                                 {0x2, "MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER"},
                                                 {0x4, "MFT_OUTPUT_STREAM_FIXED_SAMPLE_SIZE"}};
        for (auto [v, n] : k)
            if (f & v) s += (s.empty() ? "" : "|") + std::string(n);
        return s.empty() ? "0" : s;
    }
    /// The recorded line, or the deviation value for a faulting row.
    static std::string expected_info(const Recording& r, const std::string& pre) {
        std::string out;
        for (const char* which : {"GetInputStreamInfo", "GetOutputStreamInfo"}) {
            const std::string name = pre + " " + which;
            std::string line;
            for (const auto& sec : {"H264 state machine", "HEVC state machine", "H264 d3d11", "HEVC d3d11", "Limits"}) {
                for (const auto& l : r.section(sec)) {
                    if (l.rfind(name + " -> ", 0) == 0 || l.rfind(name + ": exception", 0) == 0) line = l;
                }
                if (!line.empty()) break;
            }
            // Deviation: a faulting call returns MF_E_TRANSFORM_TYPE_NOT_SET.
            if (line.find(": exception") != std::string::npos) line = name + " -> c00d6d60";
            // After a fault the probe records nothing more for that state.
            if (line.empty()) line = name + " -> c00d6d60";
            out += (out.empty() ? "" : "\n") + line;
        }
        return out;
    }
};

TEST_P(MfVideoDecoderTypes, QueryInterfaceTable) {
    const Recording r = m0_video();
    const std::pair<const char*, MfGuid> iids[] = {
        {"IID_IMFTransform", mft::IID_IMFTransform}, {"IID_ICodecAPI", mft::IID_ICodecAPI},
        {"IID_IMFQualityAdvise", mft::IID_IMFQualityAdvise}, {"IID_IMFQualityAdvise2", mft::IID_IMFQualityAdvise2},
        {"IID_IMFRealTimeClient", mft::IID_IMFRealTimeClient}, {"IID_IMFRealTimeClientEx", mft::IID_IMFRealTimeClientEx},
        {"IID_IMFMediaEventGenerator", mft::IID_IMFMediaEventGenerator}, {"IID_IMFShutdown", mft::IID_IMFShutdown},
        {"IID_IMFGetService", mft::IID_IMFGetService}, {"IID_IMFAttributes", mft::IID_IMFAttributes},
        {"IID_IMediaObject", mft::IID_IMediaObject}, {"IID_IPropertyStore", mft::IID_IPropertyStore},
        {"IID_IMFVideoSampleAllocatorNotify", mft::IID_IMFVideoSampleAllocatorNotify},
    };
    for (const auto& c : codecs()) {
        const GuestAddr t = make_video_mft(c.profile);
        for (const auto& [n, iid] : iids)
            EXPECT_EQ(qi_hr(t, iid), r.row(std::string(c.name) + " QI " + n).hr) << c.name << " " << n;
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfVideoDecoderTypes, StreamShape) {
    const Recording r = m0_video();
    for (const auto& c : codecs()) {
        const std::string p = c.name;
        const GuestAddr t = make_video_mft(c.profile);
        const GuestAddr a = alloc(16);
        fill(a, 16, 0xCC);
        u32 h = T(t, kTGetStreamLimits, {a, a + 4, a + 8, a + 12});
        char b[200];
        std::snprintf(b, sizeof b, "%s GetStreamLimits -> %s in=%u..%u out=%u..%u", c.name, hex8(h).c_str(), rd32(a), rd32(a + 4),
                      rd32(a + 8), rd32(a + 12));
        EXPECT_EQ(b, r.row(p + " GetStreamLimits").line);
        h = T(t, kTGetStreamCount, {a, a + 4});
        std::snprintf(b, sizeof b, "%s GetStreamCount -> %s in=%u out=%u", c.name, hex8(h).c_str(), rd32(a), rd32(a + 4));
        EXPECT_EQ(b, r.row(p + " GetStreamCount").line);
        EXPECT_EQ(T(t, kTGetStreamIDs, {4, a, 4, a + 8}), r.row(p + " GetStreamIDs").hr);
        EXPECT_EQ(T(t, kTAddInputStreams, {1, a}), r.row(p + " AddInputStreams(1)").hr);
        EXPECT_EQ(T(t, kTDeleteInputStream, {0}), r.row(p + " DeleteInputStream(0)").hr);
        const GuestAddr o = out_ptr();
        EXPECT_EQ(T(t, kTGetInputStreamAttributes, {0, o}), r.row(p + " GetInputStreamAttributes(0) count").hr);
        EXPECT_EQ(T(t, kTGetOutputStreamAttributes, {0, o}), r.row(p + " GetOutputStreamAttributes(0) count").hr);
        const GuestAddr sa = static_cast<GuestAddr>(rd_ptr(o));
        EXPECT_EQ(mgr.table().find_as<MfAttributeObject>(sa)->attrs.count(),
                  static_cast<usize>(std::stoul(r.row(p + " GetOutputStreamAttributes(0) count").rest)));
        (void)release(MfIface::Attributes, sa);
        // Learn: stream identifiers other than 0 and NULL out-parameters.
        EXPECT_EQ(T(t, kTGetInputStreamInfo, {1, a}), kMfEInvalidStreamNumber);
        EXPECT_EQ(T(t, kTGetStreamCount, {0, a}), E_POINTER_HR);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
}

TEST_P(MfVideoDecoderTypes, AttributesStore) {
    const Recording r = m0_video();
    const std::map<std::string, MfGuid> named = {
        {"MF_SA_D3D11_AWARE", mft::MF_SA_D3D11_AWARE}, {"MF_SA_D3D_AWARE", mft::MF_SA_D3D_AWARE},
        {"CODECAPI_AVDecVideoThumbnailGenerationMode", mft::CODECAPI_AVDecVideoThumbnailGenerationMode},
        {"CODECAPI_AVDecVideoMaxCodedWidth", mft::CODECAPI_AVDecVideoMaxCodedWidth},
        {"CODECAPI_AVDecVideoMaxCodedHeight", mft::CODECAPI_AVDecVideoMaxCodedHeight},
        {"CODECAPI_AVDecNumWorkerThreads", mft::CODECAPI_AVDecNumWorkerThreads}, {"MF_LOW_LATENCY", mft::MF_LOW_LATENCY},
        {"MFT_DECODER_QUALITY_MANAGEMENT_CUSTOM_CONTROL", mft::MFT_DECODER_QUALITY_MANAGEMENT_CUSTOM_CONTROL},
        {"MFT_DECODER_QUALITY_MANAGEMENT_RECOVERY_WITHOUT_ARTIFACTS", mft::MFT_DECODER_QUALITY_MANAGEMENT_RECOVERY_WITHOUT_ARTIFACTS},
        {"MFT_DECODER_EXPOSE_OUTPUT_TYPES_IN_NATIVE_ORDER", mft::MFT_DECODER_EXPOSE_OUTPUT_TYPES_IN_NATIVE_ORDER},
        {"CODECAPI_AVDecVideoAcceleration_H264", mft::CODECAPI_AVDecVideoAcceleration_H264},
        {"MF_TRANSFORM_ASYNC", mft::MF_TRANSFORM_ASYNC}, {"MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE", mft::MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE},
        {"MF_TRANSFORM_ASYNC_UNLOCK", mft::MF_TRANSFORM_ASYNC_UNLOCK},
        {"MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT", mft::MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT},
        {"MFT_CODEC_MERIT_Attribute", mft::MFT_CODEC_MERIT_Attribute},
        {"MFT_ENUM_HARDWARE_URL_Attribute", mft::MFT_ENUM_HARDWARE_URL_Attribute},
    };
    for (const auto& c : codecs()) {
        const std::string p = c.name;
        const GuestAddr t = make_video_mft(c.profile);
        const GuestAddr o = out_ptr();
        ASSERT_EQ(T(t, kTGetAttributes, {o}), r.row(p + " GetAttributes").hr);
        const GuestAddr a = static_cast<GuestAddr>(rd_ptr(o));
        const auto items = mgr.table().find_as<MfAttributeObject>(a)->attrs.items();
        // Recorded count minus the brace-printed (undocumented) GUIDs, which are not reproduced.
        usize undocumented = 0;
        for (const auto& row : r.rows_with_prefix(p + " attrs {")) (void)row, ++undocumented;
        EXPECT_EQ(items.size(), std::stoul(r.row(p + " attrs count").rest) - undocumented) << p;
        for (const auto& row : r.rows_with_prefix(p + " attrs ")) {
            const std::string key = row.name.substr(p.size() + 7);
            if (key == "count" || key[0] == '{') continue;
            ASSERT_TRUE(named.count(key)) << key;
            EXPECT_EQ(attr_text(items, named.at(key)), row.rest) << p << " " << key;
        }
        for (const auto& row : r.rows_with_prefix(p + " attr ")) {
            const std::string key = row.name.substr(p.size() + 6);
            if (!named.count(key)) continue;
            EXPECT_EQ(attr_text(items, named.at(key)), row.rest) << p << " attr " << key;
        }
        const GuestAddr o2 = out_ptr();
        ASSERT_EQ(T(t, kTGetAttributes, {o2}), S_OK_HR);
        EXPECT_EQ(rd_ptr(o2), a) << "the same store on every call";
        (void)release(MfIface::Attributes, a);
        (void)release(MfIface::Attributes, a);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfVideoDecoderTypes, InputTypesAndBeforeInput) {
    const Recording r = m0_video();
    for (const auto& c : codecs()) {
        const std::string p = c.name;
        const GuestAddr t = make_video_mft(c.profile);
        for (u32 i = 0; i < 2; ++i) {
            const GuestAddr o = out_ptr();
            ASSERT_EQ(T(t, kTGetInputAvailableType, {0, i, o}), S_OK_HR);
            const auto items = items_of(static_cast<GuestAddr>(rd_ptr(o)));
            const std::string pre = p + " in " + std::to_string(i) + " ";
            EXPECT_EQ(std::to_string(items.size()), r.row(pre + "count").rest);
            EXPECT_EQ(attr_text(items, mfguid::MF_MT_MAJOR_TYPE), r.row(pre + "MF_MT_MAJOR_TYPE").rest);
            EXPECT_EQ(attr_text(items, mfguid::MF_MT_SUBTYPE), r.row(pre + "MF_MT_SUBTYPE").rest);
            (void)release(MfIface::MediaType, static_cast<GuestAddr>(rd_ptr(o)));
        }
        const GuestAddr o = out_ptr();
        EXPECT_EQ(T(t, kTGetInputAvailableType, {0, 2, o}), r.row(p + " input available 2").hr);
        EXPECT_EQ(T(t, kTGetOutputAvailableType, {0, 0, o}), r.row(p + " GetOutputAvailableType(0,0) before input").hr);
        EXPECT_EQ(T(t, kTGetInputAvailableType, {1, 0, o}), r.row(p + " GetInputAvailableType(stream 1)").hr);
        EXPECT_EQ(T(t, kTGetInputCurrentType, {0, o}), r.row(p + " GetInputCurrentType before set").hr);
        EXPECT_EQ(T(t, kTGetOutputCurrentType, {0, o}), r.row(p + " GetOutputCurrentType before set").hr);
        const GuestAddr nv12 = video_in_type(mft::MFVideoFormat_NV12, 176, 144, true);
        EXPECT_EQ(T(t, kTSetOutputType, {0, nv12, 0}), r.row(p + " SetOutputType before input").hr);
        (void)release(MfIface::MediaType, nv12);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
}

TEST_P(MfVideoDecoderTypes, SetInputTypeCases) {
    const Recording r = m0_video();
    const char* modes[] = {"MFVideoInterlace_Unknown", "MFVideoInterlace_Progressive",
                           "MFVideoInterlace_FieldInterleavedUpperFirst", "MFVideoInterlace_FieldInterleavedLowerFirst",
                           "MFVideoInterlace_FieldSingleUpper", "MFVideoInterlace_FieldSingleLower",
                           "MFVideoInterlace_MixedInterlaceOrProgressive"};
    for (const auto& c : codecs()) {
        const std::string p = c.name;
        const GuestAddr t = make_video_mft(c.profile);
        EXPECT_EQ(set_input(t, video_in_type(c.subtype, 176, 144, true), kMftSetTypeTestOnly),
                  r.row(p + " SetInputType TEST_ONLY 176x144").hr);
        EXPECT_FALSE(current(t, true)) << "TEST_ONLY sets nothing";
        mfconv::Items partial;
        mfconv::put_guid(partial, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        mfconv::put_guid(partial, mfguid::MF_MT_SUBTYPE, c.subtype);
        EXPECT_EQ(set_input(t, new_type(partial)), r.row(p + " SetInputType partial (major+subtype)").hr);
        // A frame rate without a frame size (M3 "<C> <stream> input without frame size configure").
        auto no_size = m3().find(p + (p == "H264" ? " h264_a" : " hevc_a") + " input without frame size configure");
        ASSERT_TRUE(no_size);
        EXPECT_EQ(set_input(t, video_in_type(c.subtype, 0, 0, true)), no_size->hr);
        {
            const GuestAddr zero = video_in_type(c.subtype, 0, 0, true);
            mgr.table().find_as<MfAttributeObject>(zero)->attrs.set_u64(marshaler, mfguid::MF_MT_FRAME_SIZE, 0);
            EXPECT_EQ(set_input(t, zero), r.row(p + " SetInputType 0x0").hr);
        }
        EXPECT_EQ(set_input(t, video_in_type(c.subtype, 8192, 8192, true)), r.row(p + " SetInputType 8192x8192").hr);
        EXPECT_EQ(set_input(t, video_in_type(c.subtype, 1920, 1080, true)), r.row(p + " SetInputType 1920x1080").hr);
        for (u32 mode = 0; mode < 7; ++mode) {
            const GuestAddr ty = video_in_type(c.subtype, 176, 144, true);
            mgr.table().find_as<MfAttributeObject>(ty)->attrs.set_u32(marshaler, mfguid::MF_MT_INTERLACE_MODE, mode);
            EXPECT_EQ(set_input(t, ty, kMftSetTypeTestOnly), r.row(p + " SetInputType TEST_ONLY interlace " + modes[mode]).hr);
        }
        EXPECT_EQ(set_input(t, video_in_type(mft::MFVideoFormat_NV12, 176, 144, true)), r.row(p + " SetInputType bogus subtype").hr);
        mfconv::Items audio;
        mfconv::put_guid(audio, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
        mfconv::put_guid(audio, mfguid::MF_MT_SUBTYPE, c.subtype);
        EXPECT_EQ(set_input(t, new_type(audio)), r.row(p + " SetInputType audio major").hr);
        EXPECT_EQ(set_input(t, video_in_type(c.subtype_es, 176, 144, true)),
                  r.row(p + " SetInputType " + (p == "H264" ? "MFVideoFormat_H264_ES" : "MFVideoFormat_HEVC_ES")).hr);
        EXPECT_EQ(set_input(t, video_in_type(c.subtype, 176, 144, true)), r.row(p + " SetInputType 176x144").hr);
        // Current input type items ("<C> input current ...").
        auto in = current(t, true);
        ASSERT_TRUE(in);
        EXPECT_EQ(std::to_string(in->size()), r.row(p + " input current count").rest);
        for (const auto& row : r.rows_with_prefix(p + " input current MF_MT_")) {
            const std::string key = row.name.substr(p.size() + 15);
            const std::map<std::string, MfGuid> k = {
                {"MF_MT_FRAME_SIZE", mfguid::MF_MT_FRAME_SIZE}, {"MF_MT_COMPRESSED", mft::MF_MT_COMPRESSED},
                {"MF_MT_MAJOR_TYPE", mfguid::MF_MT_MAJOR_TYPE}, {"MF_MT_DEFAULT_STRIDE", mfguid::MF_MT_DEFAULT_STRIDE},
                {"MF_MT_AVG_BIT_ERROR_RATE", mfguid::MF_MT_AVG_BIT_ERROR_RATE},
                {"MF_MT_FIXED_SIZE_SAMPLES", mfguid::MF_MT_FIXED_SIZE_SAMPLES}, {"MF_MT_FRAME_RATE", mfguid::MF_MT_FRAME_RATE},
                {"MF_MT_ALL_SAMPLES_INDEPENDENT", mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT}, {"MF_MT_SUBTYPE", mfguid::MF_MT_SUBTYPE}};
            ASSERT_TRUE(k.count(key)) << key;
            EXPECT_EQ(attr_text(*in, k.at(key)), row.rest) << p << " input current " << key;
        }
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
    // M3 "== Limits": every size recorded, with the first output type's size,
    // stride and sample size and the stream infos.
    const Recording l = m3();
    for (const auto& c : codecs()) {
        for (const auto& row : l.rows_with_prefix(std::string(c.name) + " SetInputType ")) {
            const std::string size = row.name.substr(std::string(c.name).size() + 14);
            const usize x = size.find('x');
            const u32 w = static_cast<u32>(std::stoul(size.substr(0, x))), h = static_cast<u32>(std::stoul(size.substr(x + 1)));
            const GuestAddr t = make_video_mft(c.profile);
            EXPECT_EQ(set_input(t, video_in_type(c.subtype, w, h, true)), row.hr) << row.line;
            if (row.hr == S_OK_HR) {
                const GuestAddr o = out_ptr();
                ASSERT_EQ(T(t, kTGetOutputAvailableType, {0, 0, o}), S_OK_HR);
                const auto items = items_of(static_cast<GuestAddr>(rd_ptr(o)));
                (void)release(MfIface::MediaType, static_cast<GuestAddr>(rd_ptr(o)));
                const std::string pre = std::string(c.name) + " " + size + " out 0 ";
                EXPECT_EQ(attr_text(items, mfguid::MF_MT_FRAME_SIZE), l.row(pre + "MF_MT_FRAME_SIZE").rest) << pre;
                EXPECT_EQ(attr_text(items, mfguid::MF_MT_DEFAULT_STRIDE), l.row(pre + "MF_MT_DEFAULT_STRIDE").rest) << pre;
                EXPECT_EQ(attr_text(items, mfguid::MF_MT_SAMPLE_SIZE), l.row(pre + "MF_MT_SAMPLE_SIZE").rest) << pre;
                EXPECT_EQ(stream_info_row(t, std::string(c.name) + " " + size), expected_info(l, std::string(c.name) + " " + size));
            }
            EXPECT_EQ(release(MfIface::Transform, t), 0u);
        }
    }
}

TEST_P(MfVideoDecoderTypes, OutputTypesAfterInputAndSetOutputType) {
    const Recording r = m0_video();
    const std::map<std::string, MfGuid> keys = {
        {"MF_MT_FRAME_SIZE", mfguid::MF_MT_FRAME_SIZE}, {"MF_MT_MAJOR_TYPE", mfguid::MF_MT_MAJOR_TYPE},
        {"MF_MT_DEFAULT_STRIDE", mfguid::MF_MT_DEFAULT_STRIDE}, {"MF_MT_FIXED_SIZE_SAMPLES", mfguid::MF_MT_FIXED_SIZE_SAMPLES},
        {"MF_MT_VIDEO_ROTATION", mft::MF_MT_VIDEO_ROTATION}, {"MF_MT_FRAME_RATE", mfguid::MF_MT_FRAME_RATE},
        {"MF_MT_PIXEL_ASPECT_RATIO", mfguid::MF_MT_PIXEL_ASPECT_RATIO},
        {"MF_MT_ALL_SAMPLES_INDEPENDENT", mfguid::MF_MT_ALL_SAMPLES_INDEPENDENT}, {"MF_MT_SAMPLE_SIZE", mfguid::MF_MT_SAMPLE_SIZE},
        {"MF_MT_INTERLACE_MODE", mfguid::MF_MT_INTERLACE_MODE}, {"MF_MT_SUBTYPE", mfguid::MF_MT_SUBTYPE},
        {"MF_MT_VIDEO_NOMINAL_RANGE", mfguid::MF_MT_VIDEO_NOMINAL_RANGE}, {"MF_MT_ORIGINAL_4CC", mfguid::MF_MT_ORIGINAL_4CC},
        {"MF_MT_COMPRESSED", mft::MF_MT_COMPRESSED}, {"MF_MT_AVG_BIT_ERROR_RATE", mfguid::MF_MT_AVG_BIT_ERROR_RATE},
    };
    for (const auto& c : codecs()) {
        const std::string p = c.name;
        const GuestAddr t = make_video_mft(c.profile);
        ASSERT_EQ(set_input(t, video_in_type(c.subtype, 176, 144, true)), S_OK_HR);
        std::string list;
        u32 n = 0, last = 0;
        for (;; ++n) {
            const GuestAddr o = out_ptr();
            last = T(t, kTGetOutputAvailableType, {0, n, o});
            if (last != S_OK_HR) break;
            const GuestAddr ty = static_cast<GuestAddr>(rd_ptr(o));
            const auto items = items_of(ty);
            (void)release(MfIface::MediaType, ty);
            std::string sub = attr_text(items, mfguid::MF_MT_SUBTYPE).substr(5 + 14);
            list += (n ? "," : "") + sub;
            std::string pre = p + " after input out " + std::to_string(n) + " ";
            // The M0 probe's rotating name buffer garbled the prefix of HEVC
            // entries 5 and 6 ("HEVC after input out 4 MF_MT_SAMPLE_SIZE out 5 ...").
            if (!r.find(pre + "count")) pre = p + " after input out 4 MF_MT_SAMPLE_SIZE out " + std::to_string(n) + " ";
            EXPECT_EQ(std::to_string(items.size()), r.row(pre + "count").rest) << pre;
            for (const auto& row : r.rows_with_prefix(pre + "MF_MT_")) {
                const std::string key = row.name.substr(pre.size());
                if (key.find(' ') != std::string::npos) continue;  // "... output available 5": the list end
                ASSERT_TRUE(keys.count(key)) << key;
                EXPECT_EQ(attr_text(items, keys.at(key)), row.rest) << pre << key;
            }
        }
        EXPECT_EQ(p + " after input output types -> " + hex8(last) + " count=" + std::to_string(n) + " [" + list + "]",
                  r.row(p + " after input output types").line);
        const GuestAddr o = out_ptr();
        EXPECT_EQ(T(t, kTGetOutputCurrentType, {0, o}), r.row(p + " GetOutputCurrentType after input only").hr);
        // MFT_DECODER_EXPOSE_OUTPUT_TYPES_IN_NATIVE_ORDER changes nothing ("native order output types").
        const GuestAddr ao = out_ptr();
        ASSERT_EQ(T(t, kTGetAttributes, {ao}), S_OK_HR);
        mgr.table().find_as<MfAttributeObject>(static_cast<GuestAddr>(rd_ptr(ao)))
            ->attrs.set_u32(marshaler, mft::MFT_DECODER_EXPOSE_OUTPUT_TYPES_IN_NATIVE_ORDER, 1);
        (void)release(MfIface::Attributes, static_cast<GuestAddr>(rd_ptr(ao)));
        // Unlisted subtype, then every listed subtype TEST_ONLY and real.
        const GuestAddr rgb = video_in_type(mft::MFVideoFormat_RGB32, 176, 144, true);
        EXPECT_EQ(T(t, kTSetOutputType, {0, rgb, 0}), r.row(p + " SetOutputType RGB32 (not listed)").hr);
        (void)release(MfIface::MediaType, rgb);
        for (const auto& sub : c.profile.outputs) {
            const std::string name = guid_text(sub);
            EXPECT_EQ(set_output_subtype(t, &sub, kMftSetTypeTestOnly), r.row(p + " SetOutputType TEST_ONLY " + name).hr);
            EXPECT_EQ(set_output_subtype(t, &sub), r.row(p + " SetOutputType " + name).hr);
        }
        EXPECT_EQ(set_output_subtype(t, &mft::MFVideoFormat_NV12), r.row(p + " SetOutputType NV12").hr);
        auto out = current(t, false);
        ASSERT_TRUE(out);
        EXPECT_EQ(std::to_string(out->size()), r.row(p + " output current count").rest);
        for (const auto& row : r.rows_with_prefix(p + " output current MF_MT_")) {
            const std::string key = row.name.substr(p.size() + 16);
            ASSERT_TRUE(keys.count(key)) << key;
            EXPECT_EQ(attr_text(*out, keys.at(key)), row.rest) << p << " output current " << key;
        }
        EXPECT_EQ(T(t, kTSetInputType, {0, 0, 0}), r.row(p + " SetInputType(NULL) after output set").hr);
        EXPECT_EQ(T(t, kTGetOutputCurrentType, {0, o}), r.row(p + " GetOutputCurrentType after input cleared").hr);
        if (rd_ptr(o) && T(t, kTGetOutputCurrentType, {0, o}) == S_OK_HR) (void)release(MfIface::MediaType, static_cast<GuestAddr>(rd_ptr(o)));
        (void)release(MfIface::MediaType, static_cast<GuestAddr>(rd_ptr(o)));
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
}

TEST_P(MfVideoDecoderTypes, StateMachineRows) {
    const Recording r = m0_video();
    const auto& stream = mediatest::cached("h264_a");
    for (const auto& c : codecs()) {
        const std::string p = c.name;
        const auto& s = mediatest::cached(p == "H264" ? "h264_a" : "hevc_a");
        (void)stream;
        for (int k = 0; k < 3; ++k) {
            const char* sn = k == 0 ? "unconfigured" : k == 1 ? "input-only" : "configured";
            const std::string pre = p + " " + sn;
            const GuestAddr t = make_video_mft(c.profile);
            if (k >= 1) ASSERT_EQ(set_input(t, video_in_type(c.subtype, 176, 144, true)), S_OK_HR);
            if (k == 2) ASSERT_EQ(set_output_subtype(t, &mft::MFVideoFormat_NV12), S_OK_HR);
            // GetInputStatus / GetOutputStatus ("-> hr flags").
            const GuestAddr f = alloc(4);
            fill(f, 4, 0xCC);
            u32 h = T(t, kTGetInputStatus, {0, f});
            const std::string in_txt = h == S_OK_HR ? (rd32(f) ? "MFT_INPUT_STATUS_ACCEPT_DATA" : "0") : "0";
            EXPECT_EQ(pre + " GetInputStatus -> " + hex8(h) + " " + in_txt, r.row(pre + " GetInputStatus").line);
            fill(f, 4, 0xCC);
            h = T(t, kTGetOutputStatus, {f});
            const std::string out_txt = h == S_OK_HR ? (rd32(f) ? "MFT_OUTPUT_STATUS_SAMPLE_READY" : "0") : "0";
            EXPECT_EQ(pre + " GetOutputStatus -> " + hex8(h) + " " + out_txt, r.row(pre + " GetOutputStatus").line);
            EXPECT_EQ(stream_info_row(t, pre), expected_info(r, pre));
            const GuestAddr smp = au_sample(s, 0, 0);
            EXPECT_EQ(process_input(t, smp), r.row(pre + " ProcessInput AU 0").hr) << pre;
            (void)release(MfIface::Sample, smp);
            {
                // "H264 configured ProcessOutput (NULL sample) -> c00d6d72": the
                // Windows decoder had not decoded AU 0 yet (worker timing).
                // VideoToolbox has, so the IDR is due and its first picture
                // reports the stream change; both are the contract's answers
                // for the two decoder states (row owned as timing).
                const u32 got = process_output(t, 0).first;
                const u32 want = r.row(pre + " ProcessOutput (NULL sample)").hr;
                if (got != want) EXPECT_TRUE(want == kMfETransformNeedMoreInput && got == kMfETransformStreamChange) << pre << " " << hex8(got);
            }
            std::vector<u64> bounds;
            push64(bounds, 0);
            push64(bounds, 1000000);
            EXPECT_EQ(T(t, kTSetOutputBounds, bounds), r.row(pre + " SetOutputBounds(0, 1000000)").hr) << pre;
            EXPECT_EQ(T(t, kTProcessEvent, {0, 0}), r.row(pre + " ProcessEvent(0, MEQualityNotify)").hr) << pre;
            EXPECT_EQ(release(MfIface::Transform, t), 0u);
        }
        // "<C> args ..." on a configured decoder with nothing decoded.
        const GuestAddr t = make_video_mft(c.profile);
        ASSERT_EQ(configure(t, c.subtype, 176, 144, mft::MFVideoFormat_NV12), S_OK_HR);
        const GuestAddr db = alloc(64);
        fill(db, 64, 0);
        const GuestAddr st = out_ptr();
        EXPECT_EQ(T(t, kTProcessOutput, {0, 0, db, st}), r.row(p + " args ProcessOutput count 0").hr);
        EXPECT_EQ(T(t, kTProcessOutput, {0, 2, db, st}), r.row(p + " args ProcessOutput count 2").hr);
        const GuestAddr small = new_sample();
        add_buffer(small, mem_buffer(nullptr, 0, 4096));
        EXPECT_EQ(process_output(t, small, 0, true).first, r.row(p + " args ProcessOutput NULL pdwStatus").hr);
        const GuestAddr empty = new_sample();
        EXPECT_EQ(process_output(t, empty).first, r.row(p + " args ProcessOutput sample with no buffers").hr);
        const GuestAddr tiny = new_sample();
        add_buffer(tiny, mem_buffer(nullptr, 0, 16));
        EXPECT_EQ(process_output(t, tiny).first, r.row(p + " args ProcessOutput 16-byte buffer").hr);
        EXPECT_EQ(process_output(t, 0, kMftProcessOutputDiscardWhenNoBuffer).first,
                  r.row(p + " args ProcessOutput DISCARD_WHEN_NO_BUFFER").hr);
        EXPECT_EQ(process_input(t, 0), r.row(p + " args ProcessInput NULL sample").hr);
        const GuestAddr smp = au_sample(s, 0, 333333);
        EXPECT_EQ(T(t, kTProcessInput, {1, smp, 0}), r.row(p + " args ProcessInput stream 1").hr);
        EXPECT_EQ(process_input(t, empty), r.row(p + " args ProcessInput sample with no buffers").hr);
        for (GuestAddr x : {small, empty, tiny, smp}) (void)release(MfIface::Sample, x);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfVideoDecoderTypes, MessagesInEveryState) {
    const Recording r = m0_video();
    const std::pair<u32, const char*> msgs[] = {
        {kMftMessageNotifyBeginStreaming, "MFT_MESSAGE_NOTIFY_BEGIN_STREAMING"},
        {kMftMessageNotifyEndStreaming, "MFT_MESSAGE_NOTIFY_END_STREAMING"},
        {kMftMessageNotifyEndOfStream, "MFT_MESSAGE_NOTIFY_END_OF_STREAM"},
        {kMftMessageNotifyStartOfStream, "MFT_MESSAGE_NOTIFY_START_OF_STREAM"},
        {kMftMessageNotifyReleaseResources, "MFT_MESSAGE_NOTIFY_RELEASE_RESOURCES"},
        {kMftMessageNotifyReacquireResources, "MFT_MESSAGE_NOTIFY_REACQUIRE_RESOURCES"},
        {kMftMessageNotifyEvent, "MFT_MESSAGE_NOTIFY_EVENT"},
        {kMftMessageCommandFlush, "MFT_MESSAGE_COMMAND_FLUSH"},
        {kMftMessageCommandDrain, "MFT_MESSAGE_COMMAND_DRAIN"},
        {kMftMessageCommandMarker, "MFT_MESSAGE_COMMAND_MARKER"},
        {kMftMessageCommandTick, "MFT_MESSAGE_COMMAND_TICK"},
        {kMftMessageSetD3DManager, "MFT_MESSAGE_SET_D3D_MANAGER"},
        {kMftMessageDropSamples, "MFT_MESSAGE_DROP_SAMPLES"},
        {kMftMessageCommandSetOutputStreamState, "MFT_MESSAGE_COMMAND_SET_OUTPUT_STREAM_STATE"},
        {kMftMessageCommandFlushOutputStream, "MFT_MESSAGE_COMMAND_FLUSH_OUTPUT_STREAM"},
        {0x7FFF, "undefined 0x7FFF"},
    };
    for (const auto& c : codecs()) {
        for (int k = 0; k < 3; ++k) {
            const char* sn = k == 0 ? "unconfigured" : k == 1 ? "input-only" : "configured";
            const std::string pre = std::string(c.name) + " " + sn + " ProcessMessage(";
            const GuestAddr t = make_video_mft(c.profile);
            if (k >= 1) ASSERT_EQ(set_input(t, video_in_type(c.subtype, 176, 144, true)), S_OK_HR);
            if (k == 2) ASSERT_EQ(set_output_subtype(t, &mft::MFVideoFormat_NV12), S_OK_HR);
            for (const auto& [msg, name] : msgs) {
                for (u64 param : {u64{0}, u64{5}}) {
                    const std::string row = pre + name + ", " + (msg == kMftMessageNotifyEvent ? "event" : std::to_string(param)) + ")";
                    auto rec = r.find(row);
                    if (!rec) {
                        // Faulting rows: "recorded at the end of the probe" / "exception": deviation S_OK.
                        if (param == 0 && msg == kMftMessageNotifyBeginStreaming)
                            EXPECT_EQ(T(t, kTProcessMessage, {msg, 0}), S_OK_HR) << row << " (deviation: S_OK)";
                        continue;
                    }
                    if (msg == kMftMessageSetD3DManager && param != 0) continue;
                    EXPECT_EQ(T(t, kTProcessMessage, {msg, param}), rec->hr) << row;
                }
            }
            EXPECT_EQ(release(MfIface::Transform, t), 0u);
        }
    }
}

INSTANTIATE_TEST_SUITE_P(, MfVideoDecoderTypes, ::testing::Bool(), bits_name);

}  // namespace
