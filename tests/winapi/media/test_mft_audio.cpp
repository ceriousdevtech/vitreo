// SPDX-License-Identifier: LGPL-2.1-only
//
// The AAC, MP3 and MPEG-1/2 audio decoder MFTs on AudioConverter, replayed
// against the winoracle recordings section by section:
// mf_audio_mft_probe{64,32} ("AAC *", "MP3 *") and mf_m3_decoder_probe{64,32}
// ("MPEG *", "AAC more"). Each test rebuilds a whole recorded section with
// the probe's own loops (mft_audio_driver.hpp) and compares it line by line;
// the rows owned elsewhere (activation: MfBuiltinDecoders; COM class
// creation: M7) and the recorded deviations are named where they are removed
// or replaced.
#include "mft_audio_driver.hpp"

#include "media/mf_test_media.hpp"

#include <atomic>
#include <chrono>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

const std::vector<AudioStreamSpec>& aac_m0_streams() {
    // mf_audio_mft_probe main(): aac_streams.
    static const std::vector<AudioStreamSpec> k = {
        {"aac_lc48", 48000, 2, 0, 1024}, {"aac_lc44m", 44100, 1, 0, 1024}, {"aac_he48", 48000, 2, 0, 2048},
        {"aac_lc48.adts", 48000, 2, 1, 1024}};
    return k;
}
const std::vector<AudioStreamSpec>& mp3_m0_streams() {
    static const std::vector<AudioStreamSpec> k = {{"mp3_44s", 44100, 2, 0, 1152}, {"mp3_22m", 22050, 1, 0, 576}};
    return k;
}
const std::vector<AudioStreamSpec>& mpeg_streams() {
    // mf_m3_decoder_probe section_mpeg_audio.
    static const std::vector<AudioStreamSpec> k = {
        {"mp2_48s", 48000, 2, 0, 1152}, {"mp1_44s", 44100, 2, 0, 384}, {"mp2_24m", 24000, 1, 0, 1152}};
    return k;
}
const std::vector<AudioStreamSpec>& aac_more_streams() {
    static const std::vector<AudioStreamSpec> k = {
        {"aac_he2_48", 48000, 2, 0, 2048}, {"aac_51", 48000, 6, 0, 1024}, {"aac_lc48.loas", 48000, 2, 3, 1024}};
    return k;
}

struct Codec {
    const char* name;
    const MftAudioProfile& profile;
    bool m3;  // recorded by mf_m3_decoder_probe (MPEG) rather than mf_audio_mft_probe
    const AudioStreamSpec& first;
};
std::vector<Codec> codecs() {
    return {{"AAC", aac_profile(), false, aac_m0_streams()[0]},
            {"MP3", mp3_profile(), false, mp3_m0_streams()[0]},
            {"MPEG", mpeg_audio_profile(), true, mpeg_streams()[0]}};
}

class MfAudioDecoders : public MftAudioFixture {
protected:
    Recording rec(const Codec& c) { return c.m3 ? m3() : m0_audio(); }
    u32 qi_hr(GuestAddr t, const MfGuid& iid) {
        auto [h, p] = qi(MfIface::Transform, t, iid);
        if (h == S_OK_HR && p) (void)mgr.table().release(marshaler, p);
        return h;
    }
    void set_u32(GuestAddr type, const MfGuid& k, u32 v) {
        mgr.table().find_as<MfAttributeObject>(type)->attrs.set_u32(marshaler, k, v);
    }
    u32 test_only(GuestAddr t, GuestAddr type) { return set_input(t, type, kMftSetTypeTestOnly); }

    // ---- section_identity without the activation rows ------------------------------
    Lines identity_rows(const Codec& c) {
        static const std::pair<const char*, MfGuid> iids[] = {
            {"IID_IMFTransform", mft::IID_IMFTransform}, {"IID_ICodecAPI", mft::IID_ICodecAPI},
            {"IID_IMFQualityAdvise", mft::IID_IMFQualityAdvise}, {"IID_IMFQualityAdvise2", mft::IID_IMFQualityAdvise2},
            {"IID_IMFRealTimeClient", mft::IID_IMFRealTimeClient}, {"IID_IMFRealTimeClientEx", mft::IID_IMFRealTimeClientEx},
            {"IID_IMFMediaEventGenerator", mft::IID_IMFMediaEventGenerator}, {"IID_IMFShutdown", mft::IID_IMFShutdown},
            {"IID_IMFGetService", mft::IID_IMFGetService}, {"IID_IMFAttributes", mft::IID_IMFAttributes},
            {"IID_IMediaObject", mft::IID_IMediaObject}, {"IID_IPropertyStore", mft::IID_IPropertyStore},
            {"IID_IMFVideoSampleAllocatorNotify", mft::IID_IMFVideoSampleAllocatorNotify},
        };
        const std::string p = c.name;
        Lines r;
        const GuestAddr t = make_audio(c.profile);
        for (const auto& [n, iid] : iids) r.push_back(p + " QI " + n + " -> " + hex8(qi_hr(t, iid)));
        const GuestAddr a = alloc(16);
        fill(a, 16, 0xCC);
        u32 h = T(t, kTGetStreamLimits, {a, a + 4, a + 8, a + 12});
        char b[200];
        std::snprintf(b, sizeof b, "%s GetStreamLimits -> %s in=%u..%u out=%u..%u", c.name, hex8(h).c_str(), rd32(a),
                      rd32(a + 4), rd32(a + 8), rd32(a + 12));
        r.push_back(b);
        fill(a, 16, 0xCC);
        h = T(t, kTGetStreamCount, {a, a + 4});
        std::snprintf(b, sizeof b, "%s GetStreamCount -> %s in=%u out=%u", c.name, hex8(h).c_str(), rd32(a), rd32(a + 4));
        r.push_back(b);
        r.push_back(p + " GetStreamIDs -> " + hex8(T(t, kTGetStreamIDs, {4, a, 4, a + 8})));
        r.push_back(p + " AddInputStreams(1) -> " + hex8(T(t, kTAddInputStreams, {1, a})));
        r.push_back(p + " DeleteInputStream(0) -> " + hex8(T(t, kTDeleteInputStream, {0})));
        for (bool out : {false, true}) {
            const GuestAddr o = out_ptr();
            const u32 sh = T(t, out ? kTGetOutputStreamAttributes : kTGetInputStreamAttributes, {0, o});
            usize n = 0;
            if (sh == S_OK_HR) {
                const GuestAddr sa = static_cast<GuestAddr>(rd_ptr(o));
                n = mgr.table().find_as<MfAttributeObject>(sa)->attrs.count();
                (void)release(MfIface::Attributes, sa);
            }
            r.push_back(p + (out ? " GetOutputStreamAttributes(0) count -> " : " GetInputStreamAttributes(0) count -> ") +
                        hex8(sh) + " " + std::to_string(n));
        }
        const GuestAddr o = out_ptr();
        h = T(t, kTGetAttributes, {o});
        r.push_back(p + " GetAttributes -> " + hex8(h));
        if (h == S_OK_HR) {
            const GuestAddr store = static_cast<GuestAddr>(rd_ptr(o));
            // The store is this object's IMFAttributes face (QI identity).
            auto [qh, qa] = qi(MfIface::Transform, t, mft::IID_IMFAttributes);
            EXPECT_EQ(qh, S_OK_HR);
            EXPECT_EQ(qa, store) << p << ": GetAttributes and QI(IMFAttributes) are one interface";
            (void)hr(MfIface::Attributes, qa, 2);
            // Every item, then the probe's transform_attr_rows keys.
            mfconv::Items items;
            {
                const GuestAddr n = alloc(4);
                EXPECT_EQ(hr(MfIface::Attributes, store, 30, {n}), S_OK_HR);  // GetCount
                const u32 count = rd32(n);
                r.push_back(p + " attrs count -> 00000000 " + std::to_string(count));
                for (u32 i = 0; i < count; ++i) {
                    const GuestAddr key = alloc(16), pv = alloc(24);
                    fill(pv, 24, 0);
                    EXPECT_EQ(hr(MfIface::Attributes, store, 31, {i, key, pv}), S_OK_HR);  // GetItemByIndex
                    MfGuid g;
                    std::memcpy(&g, read_bytes(key, 16).data(), 16);
                    const GuestAddr v = alloc(4);
                    (void)hr(MfIface::Attributes, store, 7, {put_guid(g), v});  // GetUINT32
                    MfAttributeStore::Item it;
                    it.key = g;
                    it.vt = kVtUi4;
                    it.u32v = rd32(v);
                    items.push_back(it);
                    r.push_back(p + " attrs " + name_of(g) + " -> 00000000 u32=" + std::to_string(rd32(v)));
                }
            }
            static const std::pair<const char*, MfGuid> keys[] = {
                {"MF_SA_D3D_AWARE", mft::MF_SA_D3D_AWARE}, {"MF_SA_D3D11_AWARE", mft::MF_SA_D3D11_AWARE},
                {"MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE", mft::MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE},
                {"MF_TRANSFORM_ASYNC", mft::MF_TRANSFORM_ASYNC}, {"MF_TRANSFORM_ASYNC_UNLOCK", mft::MF_TRANSFORM_ASYNC_UNLOCK},
                {"MFT_DECODER_EXPOSE_OUTPUT_TYPES_IN_NATIVE_ORDER", mft::MFT_DECODER_EXPOSE_OUTPUT_TYPES_IN_NATIVE_ORDER},
                {"MF_LOW_LATENCY", mft::MF_LOW_LATENCY}, {"MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT", mft::MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT},
                {"MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT_PROGRESSIVE", MfGuid{}}, {"MFT_CODEC_MERIT_Attribute", mft::MFT_CODEC_MERIT_Attribute},
                {"MF_SA_REQUIRED_SAMPLE_COUNT", MfGuid{}}, {"MF_SA_REQUIRED_SAMPLE_COUNT_PROGRESSIVE", MfGuid{}},
                {"MFT_DECODER_FINAL_VIDEO_RESOLUTION_HINT", MfGuid{}}, {"MF_SA_D3D11_BINDFLAGS", MfGuid{}},
                {"MF_SA_D3D11_USAGE", MfGuid{}}, {"MFT_ENUM_HARDWARE_URL_Attribute", mft::MFT_ENUM_HARDWARE_URL_Attribute},
                {"MF_VIDEO_MAX_MB_PER_SEC", MfGuid{}},
            };
            for (const auto& [n, k] : keys) {
                // A key with no SDK constant in Vitreo's tables is not one of
                // the store's items (the count above covers every item).
                r.push_back(p + " attr " + n + " -> 00000000 " + (k == MfGuid{} ? "absent(c00d36e6)" : attr_text(items, k)));
            }
            (void)hr(MfIface::Attributes, store, 2);
        }
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
        return r;
    }
};

TEST_P(MfAudioDecoders, MediaIsTheRecordedStructure) {
    // "== Media ... stream <name>: aus=N" for the audio streams: the M3 rows
    // were recorded over exactly these in-tree streams.
    for (const auto& l : m3().section("Media")) {
        if (l.rfind("stream aac", 0) != 0 && l.rfind("stream mp", 0) != 0) continue;
        const std::string name = l.substr(7, l.find(':') - 7);
        EXPECT_EQ(l, "stream " + name + ": aus=" + std::to_string(mediatest::cached(name).aus.size()));
    }
}

TEST_P(MfAudioDecoders, IdentityAndShape) {
    for (const auto& c : codecs()) {
        SCOPED_TRACE(c.name);
        // "<C> CoCreateInstance" is COM class activation (M7); the activate
        // rows are MfBuiltinDecoders.ActivationIdentityRows.
        const Lines want = without(rec(c).section(std::string(c.name) + " identity"),
                                   {std::string(c.name) + " CoCreateInstance", std::string(c.name) + " ActivateObject",
                                    std::string(c.name) + " DetachObject", std::string(c.name) + " ShutdownObject"});
        expect_lines(want, identity_rows(c), std::string(c.name) + " identity");
    }
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfAudioDecoders, TypesRows) {
    // ---- AAC (mf_audio_mft_probe section_types_aac)
    {
        const auto& ms = mediatest::cached("aac_lc48");
        const AudioStreamSpec s48 = {"aac_lc48", 48000, 2, 0, 1024};
        Lines got;
        const GuestAddr t = make_audio(aac_profile());
        auto add = [&](const Lines& l) { got.insert(got.end(), l.begin(), l.end()); };
        add(input_type_rows(t, "AAC"));
        for (u32 p : {0u, 1u, 2u, 3u}) {
            AudioStreamSpec st = s48;
            st.payload = p;
            got.push_back("AAC SetInputType TEST_ONLY payload " + std::to_string(p) + " -> " +
                          hex8(test_only(t, aac_type(st, ms.config, 1, 0x29, false))));
        }
        const char* modes[3] = {"no user data", "user data + ASC", "user data header only"};
        for (int i = 0; i < 3; ++i)
            got.push_back(std::string("AAC SetInputType TEST_ONLY ") + modes[i] + " -> " +
                          hex8(test_only(t, aac_type(s48, ms.config, i, 0x29, false))));
        got.push_back("AAC SetInputType TEST_ONLY ASC with escape sample-rate index -> " +
                      hex8(test_only(t, aac_type(s48, ms.config, 1, 0x29, true))));
        got.push_back("AAC SetInputType TEST_ONLY profile 0xFE -> " + hex8(test_only(t, aac_type(s48, ms.config, 1, 0xFE, false))));
        for (u32 ch : {1u, 2u, 6u, 8u}) {
            AudioStreamSpec st = s48;
            st.channels = ch;
            got.push_back("AAC SetInputType TEST_ONLY channels " + std::to_string(ch) + " (no user data) -> " +
                          hex8(test_only(t, aac_type(st, ms.config, 0, 0x29, false))));
        }
        for (u32 rate : {8000u, 44100u, 48000u, 96000u, 7350u}) {
            AudioStreamSpec st = s48;
            st.rate = rate;
            got.push_back("AAC SetInputType TEST_ONLY rate " + std::to_string(rate) + " (no user data) -> " +
                          hex8(test_only(t, aac_type(st, ms.config, 0, 0x29, false))));
        }
        {
            mfconv::Items a;
            mfconv::put_guid(a, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
            mfconv::put_guid(a, mfguid::MF_MT_SUBTYPE, mft::MFAudioFormat_ADTS);
            mfconv::put_u32(a, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            mfconv::put_u32(a, mfguid::MF_MT_AUDIO_NUM_CHANNELS, 2);
            got.push_back("AAC SetInputType TEST_ONLY MFAudioFormat_ADTS -> " + hex8(test_only(t, new_type(a))));
        }
        got.push_back("AAC SetInputType raw 48k/2 + ASC -> " + hex8(set_input(t, aac_type(s48, ms.config, 1, 0x29, false))));
        add(out_list_rows(t, "AAC after input"));
        for (u32 k = 0; k < 8; ++k) {
            const GuestAddr o = out_ptr();
            if (T(t, kTGetOutputAvailableType, {0, k, o}) != S_OK_HR) break;
            const GuestAddr ot = static_cast<GuestAddr>(rd_ptr(o));
            const std::string sub = short_sub(mfconv::get_guid(items_of(ot), mfguid::MF_MT_SUBTYPE).value_or(MfGuid{}));
            const std::string pre = "AAC SetOutputType listed " + std::to_string(k);
            got.push_back(pre + " " + sub + " -> " + hex8(T(t, kTSetOutputType, {0, ot, 0})));
            set_u32(ot, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, 44100);
            got.push_back(pre + " with rate 44100 -> " + hex8(T(t, kTSetOutputType, {0, ot, kMftSetTypeTestOnly})));
            set_u32(ot, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            set_u32(ot, mfguid::MF_MT_AUDIO_NUM_CHANNELS, 1);
            got.push_back(pre + " with 1 channel -> " + hex8(T(t, kTSetOutputType, {0, ot, kMftSetTypeTestOnly})));
            set_u32(ot, mfguid::MF_MT_AUDIO_NUM_CHANNELS, 2);
            set_u32(ot, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE, 24);
            set_u32(ot, mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT, 6);
            set_u32(ot, mfguid::MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 288000);
            mgr.table().find_as<MfAttributeObject>(ot)->attrs.set_guid(marshaler, mfguid::MF_MT_SUBTYPE, mft::MFAudioFormat_PCM);
            got.push_back(pre + " as PCM24 -> " + hex8(T(t, kTSetOutputType, {0, ot, kMftSetTypeTestOnly})));
            (void)release(MfIface::MediaType, ot);
        }
        if (auto cur = current_enumerated(t, true)) add(dump_attrs("AAC input current", *cur));
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
        expect_lines(m0_audio().section("AAC types"), got, "AAC types");
    }
    // ---- MP3 (section_types_mp3)
    {
        Lines got;
        auto add = [&](const Lines& l) { got.insert(got.end(), l.begin(), l.end()); };
        const GuestAddr t = make_audio(mp3_profile());
        add(input_type_rows(t, "MP3"));
        const std::pair<u32, u32> cases[] = {{44100, 2}, {48000, 2}, {32000, 1}, {22050, 1}, {24000, 2}, {16000, 1}, {8000, 1}, {96000, 2}};
        for (const auto& [rate, ch] : cases)
            got.push_back("MP3 SetInputType TEST_ONLY " + std::to_string(rate) + "/" + std::to_string(ch) + " -> " +
                          hex8(test_only(t, mp3_type(rate, ch, false))));
        got.push_back("MP3 SetInputType TEST_ONLY 44100/2 with MPEGLAYER3WAVEFORMAT user data -> " +
                      hex8(test_only(t, mp3_type(44100, 2, true))));
        got.push_back("MP3 SetInputType TEST_ONLY MFAudioFormat_MPEG -> " +
                      hex8(test_only(t, mp3_type(44100, 2, false, mft::MFAudioFormat_MPEG))));
        got.push_back("MP3 SetInputType 44100/2 -> " + hex8(set_input(t, mp3_type(44100, 2, false))));
        add(out_list_rows(t, "MP3 after input"));
        got.push_back("MP3 SetInputType 22050/1 -> " + hex8(set_input(t, mp3_type(22050, 1, false))));
        add(out_list_rows(t, "MP3 after 22050/1 input"));
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
        expect_lines(m0_audio().section("MP3 types"), got, "MP3 types");
    }
    // ---- MPEG (mf_m3_decoder_probe section_mpeg_types)
    {
        Lines got;
        auto add = [&](const Lines& l) { got.insert(got.end(), l.begin(), l.end()); };
        const GuestAddr t = make_audio(mpeg_audio_profile());
        add(input_type_rows(t, "MPEG"));
        {
            const GuestAddr o = out_ptr();
            got.push_back("MPEG GetOutputAvailableType(0,0) before input -> " + hex8(T(t, kTGetOutputAvailableType, {0, 0, o})));
        }
        struct Case {
            u32 rate, ch;
            u16 layer;
            u32 br;
        };
        const Case cases[] = {{48000, 2, 0, 0}, {44100, 2, 0, 0}, {32000, 1, 0, 0}, {24000, 1, 0, 0}, {22050, 2, 0, 0},
                              {16000, 1, 0, 0}, {11025, 1, 0, 0}, {8000, 1, 0, 0}, {96000, 2, 0, 0}, {48000, 3, 0, 0},
                              {48000, 2, 1, 384000}, {48000, 2, 2, 192000}, {48000, 2, 4, 128000}, {44100, 2, 1, 384000},
                              {24000, 1, 2, 64000}};
        for (const auto& c : cases)
            got.push_back("MPEG SetInputType TEST_ONLY " + std::to_string(c.rate) + "/" + std::to_string(c.ch) + " layer=" +
                          std::to_string(c.layer) + " -> " + hex8(test_only(t, mpeg_type(c.rate, c.ch, c.layer, c.br))));
        got.push_back("MPEG SetInputType TEST_ONLY MFAudioFormat_MP3 -> " + hex8(test_only(t, mp3_type(44100, 2, false))));
        got.push_back("MPEG SetInputType 48000/2 -> " + hex8(set_input(t, mpeg_type(48000, 2, 0, 0))));
        {
            const GuestAddr o = out_ptr();
            const u32 h = T(t, kTGetInputCurrentType, {0, o});
            got.push_back("MPEG GetInputCurrentType -> " + hex8(h));
            if (h == S_OK_HR) (void)release(MfIface::MediaType, static_cast<GuestAddr>(rd_ptr(o)));
        }
        if (auto cur = current_enumerated(t, true)) add(dump_attrs("MPEG input current", *cur));
        add(out_list_rows(t, "MPEG after input"));
        got.push_back("MPEG SetInputType 24000/1 -> " + hex8(set_input(t, mpeg_type(24000, 1, 0, 0))));
        add(out_list_rows(t, "MPEG after 24000/1 input"));
        {
            const GuestAddr o = out_ptr();
            if (T(t, kTGetOutputAvailableType, {0, 0, o}) == S_OK_HR) {
                const GuestAddr ot = static_cast<GuestAddr>(rd_ptr(o));
                set_u32(ot, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
                got.push_back("MPEG SetOutputType listed 0 with rate 48000 -> " + hex8(T(t, kTSetOutputType, {0, ot, 0})));
                (void)release(MfIface::MediaType, ot);
            }
        }
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
        expect_lines(m3().section("MPEG types"), got, "MPEG types");
    }
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfAudioDecoders, StateMachineRows) {
    for (const auto& c : codecs()) {
        SCOPED_TRACE(c.name);
        Lines want = rec(c).section(std::string(c.name) + " state machine");
        for (auto& l : want) {
            // Deviation: Windows' MP3 decoder faults on an output sample without a
            // buffer; Vitreo refuses it with E_INVALIDARG.
            if (l == "MP3 args ProcessOutput sample with no buffers: exception c0000005")
                l = "MP3 args ProcessOutput sample with no buffers -> 80070057";
        }
        expect_lines(want, state_rows(c.profile, c.name, c.first), std::string(c.name) + " state machine");
    }
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfAudioDecoders, MessagesRows) {
    for (const auto& c : codecs()) {
        SCOPED_TRACE(c.name);
        expect_lines(rec(c).section(std::string(c.name) + " messages"), message_rows(c.profile, c.name, c.first),
                     std::string(c.name) + " messages");
    }
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfAudioDecoders, StreamingRowsM0) {
    expect_lines(m0_audio().section("AAC streaming"), stream_rows(aac_profile(), "AAC", aac_m0_streams()), "AAC streaming");
    expect_lines(m0_audio().section("MP3 streaming"), stream_rows(mp3_profile(), "MP3", mp3_m0_streams()), "MP3 streaming");
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfAudioDecoders, DrainFlushRowsM0) {
    expect_lines(m0_audio().section("AAC drain flush"), drain_flush_rows(aac_profile(), "AAC", aac_m0_streams()[0]),
                 "AAC drain flush");
    expect_lines(m0_audio().section("MP3 drain flush"), drain_flush_rows(mp3_profile(), "MP3", mp3_m0_streams()[0]),
                 "MP3 drain flush");
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfAudioDecoders, MpegAudioRows) {
    expect_lines(m3().section("MPEG streaming"), stream_rows(mpeg_audio_profile(), "MPEG", mpeg_streams()), "MPEG streaming");
    expect_lines(m3().section("MPEG drain flush"), drain_flush_rows(mpeg_audio_profile(), "MPEG", mpeg_streams()[0]),
                 "MPEG drain flush");
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

// mf_m3_decoder_probe tone_of: the dominant 300*(k+1) Hz tone of one channel.
int tone_of(const std::vector<float>& pcm, usize from, u32 frames, u32 ch, u32 c, u32 rate) {
    int best = -1;
    double best_p = 0;
    for (int k = 0; k < 6; ++k) {
        const double f = 300.0 * (k + 1), w = 2.0 * 3.14159265358979 * f / rate, cs = 2 * std::cos(w);
        double s0, s1 = 0, s2 = 0;
        for (u32 i = 0; i < frames; ++i) {
            s0 = pcm[from + usize{i} * ch + c] + cs * s1 - s2;
            s2 = s1;
            s1 = s0;
        }
        const double p = s1 * s1 + s2 * s2 - cs * s1 * s2;
        if (p > best_p) {
            best_p = p;
            best = k;
        }
    }
    return best_p > 1e-3 ? best : -1;
}

TEST_P(MfAudioDecoders, AacMoreRows) {
    const auto& p = aac_profile();
    Lines got = stream_rows(p, "AAC", aac_more_streams());
    auto add = [&](const Lines& l) { got.insert(got.end(), l.begin(), l.end()); };
    // aac_51_tones (Float, then PCM16).
    for (bool pcm16 : {false, true}) {
        const auto& ms = mediatest::cached("aac_51");
        const AudioStreamSpec st = {"aac_51", 48000, 6, 0, 1024};
        const std::string tag = pcm16 ? "AAC aac_51 PCM16" : "AAC aac_51";
        const GuestAddr t = make_audio(p);
        got.push_back(tag + " SetInputType -> " + hex8(set_input(t, aac_type(st, ms.config, 1, 0x29, false))));
        add(out_list_rows(t, tag));
        got.push_back(tag + " SetOutputType -> " + hex8(set_output_subtype(t, pcm16 ? &mft::MFAudioFormat_PCM : &mft::MFAudioFormat_Float)));
        if (auto cur = current(t, false)) {
            got.push_back(tag + " current MF_MT_AUDIO_CHANNEL_MASK -> 00000000 " + attr_text(*cur, mfguid::MF_MT_AUDIO_CHANNEL_MASK));
            got.push_back(tag + " current MF_MT_AUDIO_NUM_CHANNELS -> 00000000 " + attr_text(*cur, mfguid::MF_MT_AUDIO_NUM_CHANNELS));
            got.push_back(tag + " current MF_MT_AUDIO_BITS_PER_SAMPLE -> 00000000 " + attr_text(*cur, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE));
        }
        std::vector<float> acc;
        u32 frames = 0;
        for (usize i = 0; i <= ms.aus.size(); ++i) {
            if (i < ms.aus.size()) {
                const GuestAddr smp = au_sample(ms, i, 0);
                (void)process_input(t, smp);
                (void)release(MfIface::Sample, smp);
            } else {
                (void)T(t, kTProcessMessage, {kMftMessageCommandDrain, 0});
            }
            for (int bounded = 0; bounded < 512; ++bounded) {
                const GuestAddr smp = new_sample();
                const GuestAddr b = mem_buffer(nullptr, 0, 1u << 20);
                add_buffer(smp, b);
                if (process_output(t, smp).first != S_OK_HR) {
                    (void)release(MfIface::Sample, smp);
                    break;
                }
                auto s = mgr.table().find_as<MfSampleObject>(smp);
                auto buf = mgr.table().find_as<MfBufferObject>(s->buffers()[0]);
                GuestAddr data = 0;
                EXPECT_EQ(buf->lock(marshaler, data), S_OK_HR);
                const u32 len = buf->current_length();
                const auto bytes = read_bytes(data, len);
                (void)buf->unlock(marshaler);
                const u32 n = pcm16 ? len / 12 : len / 24;
                for (u32 k = 0; k < n && frames < 48000 * 2; ++k, ++frames) {
                    for (u32 c = 0; c < 6; ++c) {
                        if (pcm16) {
                            i16 v;
                            std::memcpy(&v, bytes.data() + (usize{k} * 6 + c) * 2, 2);
                            acc.push_back(v / 32768.0f);
                        } else {
                            float v;
                            std::memcpy(&v, bytes.data() + (usize{k} * 6 + c) * 4, 4);
                            acc.push_back(v);
                        }
                    }
                }
                (void)release(MfIface::Sample, smp);
            }
        }
        got.push_back(tag + ": frames=" + std::to_string(frames));
        if (frames > 4096)
            for (u32 c = 0; c < 6; ++c)
                got.push_back(tag + " channel " + std::to_string(c) + ": tone=" +
                              std::to_string(tone_of(acc, 2048 * 6, frames - 2048, 6, c, 48000)));
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
    // RAW_AAC1 with the AudioSpecificConfig alone as user data.
    {
        const auto& ms = mediatest::cached("aac_lc48");
        const GuestAddr t = make_audio(p);
        mfconv::Items it;
        mfconv::put_guid(it, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
        mfconv::put_guid(it, mfguid::MF_MT_SUBTYPE, raw_aac1());
        mfconv::put_u32(it, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        mfconv::put_u32(it, mfguid::MF_MT_AUDIO_NUM_CHANNELS, 2);
        mfconv::put_blob(it, mfguid::MF_MT_USER_DATA, ms.config);
        got.push_back("AAC RAW_AAC1 with ASC-only user data SetInputType -> " + hex8(set_input(t, new_type(it))));
        add(out_list_rows(t, "AAC RAW_AAC1"));
        AudioLog a;
        a.t = t;
        a.tag = "AAC RAW_AAC1 aac_lc48";
        if (set_output_subtype(t, nullptr) == S_OK_HR) {
            (void)feed(a, ms, 0, static_cast<int>(ms.aus.size()), 0, 1, 0, false, got);
            (void)drain_audio(a);
        }
        flush_log(a, a.tag, got);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
    // HE-AAC with MF_MT_AUDIO_SAMPLES_PER_SECOND = the core rate.
    {
        const auto& ms = mediatest::cached("aac_he48");
        const AudioStreamSpec core = {"aac_he48", 24000, 2, 0, 2048};
        const GuestAddr t = make_audio(p);
        got.push_back("AAC HE input rate 24000 (core) SetInputType -> " + hex8(set_input(t, aac_type(core, ms.config, 1, 0x29, false))));
        add(out_list_rows(t, "AAC HE core rate"));
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
    // aac_queue_depth.
    for (const AudioStreamSpec& st : {aac_more_streams()[0], aac_m0_streams()[0]}) {
        const auto& ms = mediatest::cached(st.file);
        const GuestAddr t = make_audio(p);
        (void)configure_audio(p, t, st, ms);
        int accepted = 0;
        u32 h = S_OK_HR;
        for (int i = 0; i < 200; ++i) {
            const GuestAddr smp = au_sample(ms, static_cast<usize>(i) % ms.aus.size(), 0);
            h = process_input(t, smp);
            (void)release(MfIface::Sample, smp);
            if (h != S_OK_HR) break;
            ++accepted;
        }
        got.push_back(std::string("AAC ") + st.file + ": accepted without pulling until NOTACCEPTING=" + std::to_string(accepted) +
                      " end=" + hex8(h));
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
    expect_lines(m3().section("AAC more"), got, "AAC more");
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfAudioDecoders, ChunkedInputReframes) {
    // mp3_44s fed as 7-byte samples: the same frames as the recorded
    // "split 200" pass ("mp3_44s split 200: outputs=40 frames=45552").
    const auto& ms = mediatest::cached("mp3_44s");
    const GuestAddr t = make_audio(mp3_profile());
    ASSERT_EQ(configure_audio(mp3_profile(), t, mp3_m0_streams()[0], ms), S_OK_HR);
    AudioLog a;
    a.t = t;
    a.tag = "chunked";
    for (usize off = 0; off < ms.bytes.size(); off += 7) {
        const usize n = std::min<usize>(7, ms.bytes.size() - off);
        const GuestAddr smp = new_sample();
        add_buffer(smp, mem_buffer(ms.bytes.data() + off, n));
        ASSERT_EQ(process_input(t, smp), S_OK_HR);
        (void)release(MfIface::Sample, smp);
        (void)pull_audio(a, 64);
    }
    EXPECT_EQ(drain_audio(a), kMfETransformNeedMoreInput);
    EXPECT_EQ(a.frames, u64{45552});
    EXPECT_EQ(release(MfIface::Transform, t), 0u);
}

TEST_P(MfAudioDecoders, LeadingSilenceIsTheDelayDifference) {
    // The samples AudioToolbox trims beyond
    // Windows' decoder delay come out as silence at the start, so counts and
    // times match; the decoded samples follow them.
    struct Want {
        const MftAudioProfile& p;
        AudioStreamSpec st;
        u32 first_frames, silent;
    };
    const Want wants[] = {{aac_profile(), aac_more_streams()[0], 2048, 962},   // HE-AAC v2: Windows 0, AudioToolbox 962
                          {mpeg_audio_profile(), mpeg_streams()[0], 1152, 241},  // Layer II: Windows 0, AudioToolbox 241
                          {mp3_profile(), mp3_m0_streams()[0], 624, 1}};       // Layer III: Windows 528, AudioToolbox 529
    for (const auto& w : wants) {
        SCOPED_TRACE(w.st.file);
        const auto& ms = mediatest::cached(w.st.file);
        const GuestAddr t = make_audio(w.p);
        ASSERT_EQ(configure_audio(w.p, t, w.st, ms), S_OK_HR);
        std::vector<u8> first;
        u32 block = 0;
        for (usize i = 0; i < ms.aus.size() && first.empty(); ++i) {
            const GuestAddr smp = au_sample(ms, i, 0);
            ASSERT_EQ(process_input(t, smp), S_OK_HR);
            (void)release(MfIface::Sample, smp);
            const GuestAddr out = new_sample();
            add_buffer(out, mem_buffer(nullptr, 0, out_size(t)));
            if (process_output(t, out).first == S_OK_HR) {
                auto s = mgr.table().find_as<MfSampleObject>(out);
                auto b = mgr.table().find_as<MfBufferObject>(s->buffers()[0]);
                GuestAddr data = 0;
                ASSERT_EQ(b->lock(marshaler, data), S_OK_HR);
                first = read_bytes(data, b->current_length());
                (void)b->unlock(marshaler);
                block = out_block(t);
            }
            (void)release(MfIface::Sample, out);
        }
        ASSERT_FALSE(first.empty());
        EXPECT_EQ(first.size() / block, w.first_frames);
        for (usize i = 0; i < usize{w.silent} * block; ++i) ASSERT_EQ(first[i], 0) << i;
        if (w.p.family == MftAudioFamily::Aac) {
            // The decoder's own samples follow the inserted silence (aac_he2_48 is a tone).
            bool signal = false;
            for (usize i = usize{w.silent} * block; i < first.size(); ++i) signal = signal || first[i] != 0;
            EXPECT_TRUE(signal);
        }
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfAudioDecoders, ReleaseWithPendingOutputLeavesNoObjects) {
    for (int rep = 0; rep < 5; ++rep) {
        for (const auto& c : codecs()) {
            const auto& ms = mediatest::cached(c.first.file);
            const GuestAddr t = make_audio(c.profile);
            ASSERT_EQ(configure_audio(c.profile, t, c.first, ms), S_OK_HR);
            for (usize i = 0; i < 2; ++i) {
                const GuestAddr smp = au_sample(ms, i, 0);
                (void)process_input(t, smp);
                (void)release(MfIface::Sample, smp);
            }
            EXPECT_EQ(release(MfIface::Transform, t), 0u);
        }
    }
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfAudioDecoders, SmallBufferKeepsOutput) {
    // A buffer smaller than one decoded frame is MF_E_BUFFERTOOSMALL and the
    // output stays for the next call (Learn ProcessOutput: the client
    // allocates GetOutputStreamInfo's cbSize).
    const auto& ms = mediatest::cached("aac_lc48");
    const GuestAddr t = make_audio(aac_profile());
    ASSERT_EQ(configure_audio(aac_profile(), t, aac_m0_streams()[0], ms), S_OK_HR);
    AudioLog a;
    a.t = t;
    a.tag = "after";
    // AAC outputs a frame once the next one has arrived (one frame behind).
    for (usize i : {usize{3}, usize{4}}) {
        const GuestAddr in = au_sample(ms, i, 0);
        ASSERT_EQ(process_input(t, in), S_OK_HR);
        (void)release(MfIface::Sample, in);
        if (i == 3) EXPECT_EQ(pull_audio(a, 4), kMfETransformNeedMoreInput);
    }
    ASSERT_EQ(a.outputs, 0);
    const GuestAddr bad = new_sample();
    add_buffer(bad, mem_buffer(nullptr, 0, 1024 * 8 - 1));
    EXPECT_EQ(process_output(t, bad).first, kMfEBufferTooSmall);
    (void)release(MfIface::Sample, bad);
    EXPECT_EQ(pull_audio(a, 4), kMfETransformNeedMoreInput);
    ASSERT_EQ(a.outputs, 1);
    EXPECT_EQ(a.first_time, ms.aus[3].pts);
    EXPECT_EQ(a.frames, 1024u);
    EXPECT_EQ(release(MfIface::Transform, t), 0u);
}

TEST_P(MfAudioDecoders, InputAndOutputOnTwoGuestThreads) {
    // Learn: a synchronous MFT's ProcessInput and ProcessOutput may be called
    // from different threads. A feeder thread feeds the whole stream
    // (retrying on MF_E_NOTACCEPTING) and drains; this thread pulls. Every
    // frame arrives once, in time order.
    struct Case {
        const MftAudioProfile& p;
        AudioStreamSpec st;
        u64 frames;
    };
    const Case cases[] = {{aac_profile(), aac_m0_streams()[0], 61440},   // "aac_lc48: frames=61440"
                          {mp3_profile(), mp3_m0_streams()[0], 45552},   // "mp3_44s: frames=45552"
                          {mpeg_audio_profile(), mpeg_streams()[0], 34560}};  // "mp2_48s: frames=34560"
    for (const auto& c : cases) {
        SCOPED_TRACE(c.st.file);
        const auto& ms = mediatest::cached(c.st.file);
        const GuestAddr t = make_audio(c.p);
        ASSERT_EQ(configure_audio(c.p, t, c.st, ms), S_OK_HR);
        std::vector<GuestAddr> samples;
        for (usize i = 0; i < ms.aus.size(); ++i) samples.push_back(au_sample(ms, i, 0));
        std::atomic<bool> fed{false};
        std::thread feeder([&] {
            cpu::CpuState c2;
            init_cpu(c2, 1);
            Marshaler m2{memory};
            m2.attach_cpu(c2);
            auto obj = mgr.table().find(t)->object;
            for (GuestAddr smp : samples) {
                for (int tries = 0; tries < 20000; ++tries) {
                    place_args_on(c2, {t, 0, smp, 0});
                    const u32 h = static_cast<u32>(obj->call(MfIface::Transform, kTProcessInput, m2));
                    if (h != kMfENotAccepting) {
                        EXPECT_EQ(h, S_OK_HR);
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::microseconds(100));
                }
            }
            // Wait until the puller has taken what can be taken, then drain.
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            place_args_on(c2, {t, kMftMessageCommandDrain, 0});
            (void)obj->call(MfIface::Transform, kTProcessMessage, m2);
            fed = true;
        });
        AudioLog a;
        a.t = t;
        a.tag = c.st.file;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (a.frames < c.frames && std::chrono::steady_clock::now() < deadline) {
            const bool done = fed.load();
            if (pull_audio(a, 1) != S_FALSE_HR) {
                if (done && a.frames < c.frames) (void)pull_audio(a, 64);
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        }
        feeder.join();
        (void)pull_audio(a, 64);
        EXPECT_EQ(a.frames, c.frames);
        i64 last = -1;
        for (const auto& row : a.rows) {
            const auto tm = field(row, "time");
            ASSERT_TRUE(tm.has_value()) << row;
            EXPECT_GT(*tm, last) << row;
            last = *tm;
        }
        for (GuestAddr smp : samples) (void)release(MfIface::Sample, smp);
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
}

TEST_P(MfAudioDecoders, GarbageInputIsDroppedThenDecodes) {
    // Review focus 3: random bytes before the stream are no frame (MPEG
    // re-framing skips them; an AAC access unit that does not decode gives
    // no output), never a crash; the stream that follows decodes in full.
    const auto& junk = mediatest::cached("garbage");
    struct Case {
        const MftAudioProfile& p;
        AudioStreamSpec st;
    };
    const Case cases[] = {{aac_profile(), aac_m0_streams()[0]}, {mp3_profile(), mp3_m0_streams()[0]},
                          {mpeg_audio_profile(), mpeg_streams()[0]}};
    for (const auto& c : cases) {
        SCOPED_TRACE(c.st.file);
        const auto& ms = mediatest::cached(c.st.file);
        const GuestAddr t = make_audio(c.p);
        ASSERT_EQ(configure_audio(c.p, t, c.st, ms), S_OK_HR);
        AudioLog a;
        a.t = t;
        a.tag = "garbage";
        for (usize off = 0; off < 512; off += 64) {
            const GuestAddr smp = new_sample();
            add_buffer(smp, mem_buffer(junk.bytes.data() + off, 64));
            EXPECT_EQ(process_input(t, smp), S_OK_HR);
            (void)release(MfIface::Sample, smp);
            (void)pull_audio(a, 64);
        }
        a.outputs = 0;
        a.frames = 0;
        Lines ignored;
        (void)feed(a, ms, 0, static_cast<int>(ms.aus.size()), 0, 1, 0, false, ignored);
        (void)drain_audio(a);
        // Whole frames of the stream decode; the frame count may differ only
        // by what the garbage did to the decoder's start-up (none here).
        EXPECT_GE(a.frames, u64{c.st.fpp} * (ms.aus.size() - 2));
        EXPECT_EQ(release(MfIface::Transform, t), 0u);
    }
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

INSTANTIATE_TEST_SUITE_P(, MfAudioDecoders, ::testing::Bool(), bits_name);

}  // namespace
