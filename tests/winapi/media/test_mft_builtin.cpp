// SPDX-License-Identifier: LGPL-2.1-only
//
// The built-in decoders behind register_builtin_decoders() (activation
// identity rows of mf_video_mft_probe / mf_audio_mft_probe "<C> identity" and
// mf_m3_decoder_probe "MPEG identity"), the catalogue promises, and the
// ownership sweep: every row of the decoder recordings is replayed by a named
// test or listed with the reason it is not reproduced.
#include "mft_audio_driver.hpp"

#include "winapi/media/mfplat/mf_activate.hpp"
#include "winapi/media/mfplat/mf_transform_catalogue.hpp"
#include "winapi/media/mft/mft_audio_profile.hpp"
#include "winapi/media/mft/mft_builtin_decoders.hpp"
#include "winapi/media/mft/mft_video_profile.hpp"

#include <fstream>
#include <sstream>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

class MfBuiltinDecoders : public MftAudioFixture {
protected:
    std::pair<u32, GuestAddr> activate(GuestAddr act) {
        const GuestAddr out = out_ptr();
        const u32 h = hr(MfIface::Activate, act, 33, {put_guid(mft::IID_IMFTransform), out});
        return {h, static_cast<GuestAddr>(rd_ptr(out))};
    }
    bool same(GuestAddr a, GuestAddr b) {
        auto ea = mgr.table().find(a), eb = mgr.table().find(b);
        return ea && eb && ea->object.get() == eb->object.get();
    }
};

TEST_P(MfBuiltinDecoders, ActivationIdentityRows) {
    ASSERT_EQ(seed_inbox_transforms(*mgr.services().registry), 0u);
    register_builtin_decoders(mgr);
    const Recording v = m0_video();
    // H.264: the persistent registration's COM-class activate.
    {
        MftRegistration reg{};
        bool found = false;
        for (const auto& e : mgr.transforms().read_persistent(mft::MFT_CATEGORY_VIDEO_DECODER, !is64))
            if (e.clsid == mft::CLSID_CMSH264DecoderMFT) { reg = e; found = true; }
        ASSERT_TRUE(found);
        const GuestAddr act = mf_new_transform_activate(marshaler, mgr.runtime(), mgr.transforms(), reg);
        auto [h1, o1] = activate(act);
        EXPECT_EQ(h1, v.row("H264 ActivateObject").hr);
        ASSERT_TRUE(mgr.table().find_as<MfVideoDecoderMft>(o1)) << "the built-in decoder";
        auto [h2, o2] = activate(act);
        EXPECT_EQ(h2, v.row("H264 ActivateObject twice").hr);
        EXPECT_EQ(same(o1, o2), v.row("H264 ActivateObject twice").rest == "same");
        EXPECT_EQ(hr(MfIface::Activate, act, 35), v.row("H264 DetachObject").hr);
        auto [h3, o3] = activate(act);
        EXPECT_EQ(h3, v.row("H264 ActivateObject after DetachObject").hr);
        EXPECT_EQ(same(o1, o3), v.row("H264 ActivateObject after DetachObject").rest == "same");
        EXPECT_EQ(hr(MfIface::Activate, act, 34), v.row("H264 ShutdownObject").hr);
        auto [h4, o4] = activate(act);
        EXPECT_EQ(h4, v.row("H264 ActivateObject after ShutdownObject").hr);
        EXPECT_EQ(same(o1, o4), v.row("H264 ActivateObject after ShutdownObject").rest == "same");
        for (GuestAddr o : {o1, o2, o3, o4}) (void)release(MfIface::Transform, o);
        EXPECT_EQ(release(MfIface::Activate, act), 0u);
    }
    // HEVC: the packaged activate.
    {
        auto snap = mgr.transforms().snapshot(mft::MFT_CATEGORY_VIDEO_DECODER, !is64);
        ASSERT_EQ(snap.packaged.size(), 1u);
        const GuestAddr act = mf_new_transform_activate(marshaler, mgr.runtime(), mgr.transforms(), snap.packaged[0]);
        auto [h1, o1] = activate(act);
        EXPECT_EQ(h1, v.row("HEVC ActivateObject").hr);
        ASSERT_TRUE(mgr.table().find_as<MfVideoDecoderMft>(o1));
        auto [h2, o2] = activate(act);
        EXPECT_EQ(same(o1, o2), v.row("HEVC ActivateObject twice").rest == "same");
        EXPECT_EQ(hr(MfIface::Activate, act, 35), v.row("HEVC DetachObject").hr);
        auto [h3, o3] = activate(act);
        EXPECT_EQ(same(o1, o3), v.row("HEVC ActivateObject after DetachObject").rest == "same");
        EXPECT_EQ(hr(MfIface::Activate, act, 34), v.row("HEVC ShutdownObject").hr);
        auto [h4, o4] = activate(act);
        EXPECT_EQ(same(o3, o4), v.row("HEVC ActivateObject after ShutdownObject").rest == "same");
        for (GuestAddr o : {o1, o2, o3, o4}) (void)release(MfIface::Transform, o);
        EXPECT_EQ(release(MfIface::Activate, act), 0u);
    }
    // AAC, MP3 (mf_audio_mft_probe "<C> identity") and MPEG audio
    // (mf_m3_decoder_probe "MPEG identity"): the COM-class activates.
    const Recording au = m0_audio(), m3r = m3();
    const std::tuple<const char*, MfGuid, const Recording*> audio[] = {
        {"AAC", mft::CLSID_MSAACDecMFT, &au}, {"MP3", mft::CLSID_CMP3DecMediaObject, &au},
        {"MPEG", mft::CLSID_CMSMPEGAudDecMFT, &m3r}};
    for (const auto& [name, clsid, r] : audio) {
        SCOPED_TRACE(name);
        const std::string p = name;
        MftRegistration reg{};
        bool found = false;
        for (const auto& e : mgr.transforms().read_persistent(mft::MFT_CATEGORY_AUDIO_DECODER, !is64))
            if (e.clsid == clsid) { reg = e; found = true; }
        ASSERT_TRUE(found);
        const GuestAddr act = mf_new_transform_activate(marshaler, mgr.runtime(), mgr.transforms(), reg);
        auto [h1, o1] = activate(act);
        EXPECT_EQ(h1, r->row(p + " ActivateObject").hr);
        ASSERT_TRUE(mgr.table().find_as<MfAudioDecoderMft>(o1)) << "the built-in decoder";
        auto [h2, o2] = activate(act);
        EXPECT_EQ(h2, r->row(p + " ActivateObject twice").hr);
        EXPECT_EQ(same(o1, o2), r->row(p + " ActivateObject twice").rest == "same");
        EXPECT_EQ(hr(MfIface::Activate, act, 35), r->row(p + " DetachObject").hr);
        EXPECT_EQ(hr(MfIface::Activate, act, 34), r->row(p + " ShutdownObject").hr);
        auto [h4, o4] = activate(act);
        EXPECT_EQ(h4, r->row(p + " ActivateObject after ShutdownObject").hr);
        EXPECT_EQ(same(o1, o4), r->row(p + " ActivateObject after ShutdownObject").rest == "same");
        for (GuestAddr o : {o1, o2, o4}) (void)release(MfIface::Transform, o);
        EXPECT_EQ(release(MfIface::Activate, act), 0u);
    }
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfBuiltinDecoders, AudioCatalogueSubtypesAreKept) {
    // Each catalogue input subtype of the audio decoders
    // is accepted by SetInputType with the minimal attributes its rows use,
    // and each output subtype is produced by the MFT's list.
    for (const auto& e : mft_catalogue()) {
        const MftAudioProfile* p = nullptr;
        if (e.clsid && *e.clsid == mft::CLSID_MSAACDecMFT) p = &aac_profile();
        if (e.clsid && *e.clsid == mft::CLSID_CMP3DecMediaObject) p = &mp3_profile();
        if (e.clsid && *e.clsid == mft::CLSID_CMSMPEGAudDecMFT) p = &mpeg_audio_profile();
        if (!p) continue;
        SCOPED_TRACE(p->name);
        std::vector<MfGuid> produced;
        for (const auto& in : e.inputs) {
            const GuestAddr t = make_audio(*p);
            mfconv::Items it;
            mfconv::put_guid(it, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
            mfconv::put_guid(it, mfguid::MF_MT_SUBTYPE, in.subtype);
            mfconv::put_u32(it, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            mfconv::put_u32(it, mfguid::MF_MT_AUDIO_NUM_CHANNELS, 2);
            const auto& asc = mediatest::cached("aac_lc48").config;
            if (in.subtype == mft::MFAudioFormat_AAC) {
                std::vector<u8> ud(12, 0);  // "user data + ASC"
                ud.insert(ud.end(), asc.begin(), asc.end());
                mfconv::put_blob(it, mfguid::MF_MT_USER_DATA, ud);
            } else if (in.subtype == raw_aac1()) {
                mfconv::put_blob(it, mfguid::MF_MT_USER_DATA, asc);  // "RAW_AAC1 with ASC-only user data"
            }
            EXPECT_EQ(set_input(t, new_type(it)), S_OK_HR) << name_of(in.subtype);
            for (u32 i = 0;; ++i) {
                const GuestAddr o = out_ptr();
                if (T(t, kTGetOutputAvailableType, {0, i, o}) != S_OK_HR) break;
                const GuestAddr ot = static_cast<GuestAddr>(rd_ptr(o));
                produced.push_back(mfconv::get_guid(items_of(ot), mfguid::MF_MT_SUBTYPE).value_or(MfGuid{}));
                (void)release(MfIface::MediaType, ot);
            }
            EXPECT_EQ(release(MfIface::Transform, t), 0u);
        }
        for (const auto& out : e.outputs)
            EXPECT_NE(std::find(produced.begin(), produced.end(), out.subtype), produced.end()) << name_of(out.subtype);
    }
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfBuiltinDecoders, CatalogueSubtypesAreKept) {
    // Every listed subtype is a promise. Each catalogue
    // input subtype of the video decoders is accepted by SetInputType; each
    // output subtype is produced by the MFT's list, except HEVC's 420O, which
    // the Windows enumeration lists and its MFT does not ("HEVC after input
    // output types" vs the M2 catalogue): both are recorded Windows behaviour.
    for (const auto& e : mft_catalogue()) {
        const MftVideoProfile* p = nullptr;
        if (e.clsid && *e.clsid == mft::CLSID_CMSH264DecoderMFT) p = &h264_profile();
        if (!e.clsid && e.category == mft::MFT_CATEGORY_VIDEO_DECODER) p = &hevc_profile();
        if (!p) continue;
        for (const auto& in : e.inputs) {
            const GuestAddr t = make_video_mft(*p);
            EXPECT_EQ(set_input(t, video_in_type(in.subtype, 176, 144, true)), S_OK_HR);
            EXPECT_EQ(release(MfIface::Transform, t), 0u);
        }
        for (const auto& out : e.outputs) {
            const bool listed = std::find(p->outputs.begin(), p->outputs.end(), out.subtype) != p->outputs.end();
            EXPECT_TRUE(listed || (p == &hevc_profile() && out.subtype == mft::MFVideoFormat_420O)) << p->name;
        }
    }
}

TEST_P(MfBuiltinDecoders, NotRegisteredInProduction) {
    // A manager as production builds it: no built-in decoder class or
    // packaged host until M7 calls register_builtin_decoders().
    EXPECT_FALSE(mgr.transforms().host_class(mft::CLSID_CMSH264DecoderMFT).has_value());
    EXPECT_FALSE(mgr.transforms().packaged_host(u"Vitreo HEVC Video Decoder MFT").has_value());
    for (const MfGuid& c : {mft::CLSID_MSAACDecMFT, mft::CLSID_CMP3DecMediaObject, mft::CLSID_CMSMPEGAudDecMFT})
        EXPECT_FALSE(mgr.transforms().host_class(c).has_value());
    register_builtin_decoders(mgr);
    EXPECT_TRUE(mgr.transforms().host_class(mft::CLSID_CMSH264DecoderMFT).has_value());
    EXPECT_TRUE(mgr.transforms().packaged_host(u"Vitreo HEVC Video Decoder MFT").has_value());
    for (const MfGuid& c : {mft::CLSID_MSAACDecMFT, mft::CLSID_CMP3DecMediaObject, mft::CLSID_CMSMPEGAudDecMFT})
        EXPECT_TRUE(mgr.transforms().host_class(c).has_value());
}

INSTANTIATE_TEST_SUITE_P(, MfBuiltinDecoders, ::testing::Bool(), bits_name);

// ---- ownership sweep --------------------------------------------------------------

struct Owner {
    const char* file;     // probe name
    const char* section;  // recording section
    const char* prefix;   // row prefix within it ("" = every row)
    const char* test;     // owning test, or nullptr with a reason
    const char* reason;
};

// Longest matching prefix wins. A row with no owner fails the sweep.
const std::vector<Owner>& owners() {
    static const std::vector<Owner> k = {
        // mf_video_mft_probe (M0)
        {"mf_video_mft_probe", "H264 identity", "H264 CoCreateInstance", nullptr, "COM class activation is M7 (msmpeg2vdec DllGetClassObject)"},
        {"mf_video_mft_probe", "H264 identity", "H264 Activate", "MfBuiltinDecoders.ActivationIdentityRows/x64", nullptr},
        {"mf_video_mft_probe", "H264 identity", "H264 DetachObject", "MfBuiltinDecoders.ActivationIdentityRows/x64", nullptr},
        {"mf_video_mft_probe", "H264 identity", "H264 ShutdownObject", "MfBuiltinDecoders.ActivationIdentityRows/x64", nullptr},
        {"mf_video_mft_probe", "H264 identity", "H264 QI", "MfVideoDecoderTypes.QueryInterfaceTable/x64", nullptr},
        {"mf_video_mft_probe", "H264 identity", "H264 Get", "MfVideoDecoderTypes.StreamShape/x64", nullptr},
        {"mf_video_mft_probe", "H264 identity", "H264 AddInputStreams", "MfVideoDecoderTypes.StreamShape/x64", nullptr},
        {"mf_video_mft_probe", "H264 identity", "H264 DeleteInputStream", "MfVideoDecoderTypes.StreamShape/x64", nullptr},
        {"mf_video_mft_probe", "H264 identity", "H264 GetAttributes", "MfVideoDecoderTypes.AttributesStore/x64", nullptr},
        {"mf_video_mft_probe", "H264 identity", "H264 attr", "MfVideoDecoderTypes.AttributesStore/x64", nullptr},
        {"mf_video_mft_probe", "H264 identity", "H264 attrs {", nullptr, "undocumented attribute GUID (no SDK name)"},
        {"mf_video_mft_probe", "H264 identity", "H264 CODECAPI_", "MfVideoDecoderControls.CodecApiM0Rows/x64", nullptr},
        {"mf_video_mft_probe", "H264 identity", "H264 MF_LOW_LATENCY", "MfVideoDecoderControls.CodecApiM0Rows/x64", nullptr},
        {"mf_video_mft_probe", "H264 types", "", "MfVideoDecoderTypes.OutputTypesAfterInputAndSetOutputType/x64", nullptr},
        {"mf_video_mft_probe", "H264 types", "H264 SetInputType", "MfVideoDecoderTypes.SetInputTypeCases/x64", nullptr},
        {"mf_video_mft_probe", "H264 types", "H264 in", "MfVideoDecoderTypes.InputTypesAndBeforeInput/x64", nullptr},
        {"mf_video_mft_probe", "H264 types", "H264 input current", "MfVideoDecoderTypes.SetInputTypeCases/x64", nullptr},
        {"mf_video_mft_probe", "H264 types", "H264 Get", "MfVideoDecoderTypes.InputTypesAndBeforeInput/x64", nullptr},
        {"mf_video_mft_probe", "H264 state machine", "", "MfVideoDecoderTypes.StateMachineRows/x64", nullptr},
        {"mf_video_mft_probe", "H264 messages", "", "MfVideoDecoderTypes.MessagesInEveryState/x64", nullptr},
        {"mf_video_mft_probe", "H264 streaming", "", nullptr, "re-recorded over the in-tree media: mf_m3_decoder_probe == Streaming"},
        {"mf_video_mft_probe", "H264 streaming", "H264 1080 before stream", "MfVideoDecoderStreaming.ReplayM0StructureFreeRows/x64", nullptr},
        {"mf_video_mft_probe", "H264 stream change", "", nullptr, "re-recorded over the in-tree media: mf_m3_decoder_probe == Streaming"},
        {"mf_video_mft_probe", "H264 drain flush", "", nullptr, "re-recorded over the in-tree media: mf_m3_decoder_probe == Streaming"},
        {"mf_video_mft_probe", "H264 d3d11", "", nullptr, "D3D mode is M4"},
        {"mf_video_mft_probe", "HEVC identity", "HEVC CoCreateInstance", nullptr, "the packaged decoder has no COM class (REGDB_E_CLASSNOTREG)"},
        {"mf_video_mft_probe", "HEVC identity", "HEVC Activate", "MfBuiltinDecoders.ActivationIdentityRows/x64", nullptr},
        {"mf_video_mft_probe", "HEVC identity", "HEVC DetachObject", "MfBuiltinDecoders.ActivationIdentityRows/x64", nullptr},
        {"mf_video_mft_probe", "HEVC identity", "HEVC ShutdownObject", "MfBuiltinDecoders.ActivationIdentityRows/x64", nullptr},
        {"mf_video_mft_probe", "HEVC identity", "HEVC QI", "MfVideoDecoderTypes.QueryInterfaceTable/x64", nullptr},
        {"mf_video_mft_probe", "HEVC identity", "HEVC Get", "MfVideoDecoderTypes.StreamShape/x64", nullptr},
        {"mf_video_mft_probe", "HEVC identity", "HEVC AddInputStreams", "MfVideoDecoderTypes.StreamShape/x64", nullptr},
        {"mf_video_mft_probe", "HEVC identity", "HEVC DeleteInputStream", "MfVideoDecoderTypes.StreamShape/x64", nullptr},
        {"mf_video_mft_probe", "HEVC identity", "HEVC GetAttributes", "MfVideoDecoderTypes.AttributesStore/x64", nullptr},
        {"mf_video_mft_probe", "HEVC identity", "HEVC attr", "MfVideoDecoderTypes.AttributesStore/x64", nullptr},
        {"mf_video_mft_probe", "HEVC identity", "HEVC attrs {", nullptr, "undocumented attribute GUID (no SDK name)"},
        {"mf_video_mft_probe", "HEVC types", "", "MfVideoDecoderTypes.OutputTypesAfterInputAndSetOutputType/x64", nullptr},
        {"mf_video_mft_probe", "HEVC types", "HEVC SetInputType", "MfVideoDecoderTypes.SetInputTypeCases/x64", nullptr},
        {"mf_video_mft_probe", "HEVC types", "HEVC in", "MfVideoDecoderTypes.InputTypesAndBeforeInput/x64", nullptr},
        {"mf_video_mft_probe", "HEVC types", "HEVC input current", "MfVideoDecoderTypes.SetInputTypeCases/x64", nullptr},
        {"mf_video_mft_probe", "HEVC types", "HEVC Get", "MfVideoDecoderTypes.InputTypesAndBeforeInput/x64", nullptr},
        {"mf_video_mft_probe", "HEVC state machine", "", "MfVideoDecoderTypes.StateMachineRows/x64", nullptr},
        {"mf_video_mft_probe", "HEVC messages", "", "MfVideoDecoderTypes.MessagesInEveryState/x64", nullptr},
        {"mf_video_mft_probe", "HEVC streaming", "", nullptr, "re-recorded over the in-tree media: mf_m3_decoder_probe == Streaming"},
        {"mf_video_mft_probe", "HEVC streaming", "HEVC 1080 before stream", "MfVideoDecoderStreaming.ReplayM0StructureFreeRows/x64", nullptr},
        {"mf_video_mft_probe", "HEVC stream change", "", nullptr, "re-recorded over the in-tree media: mf_m3_decoder_probe == Streaming"},
        {"mf_video_mft_probe", "HEVC drain flush", "", nullptr, "re-recorded over the in-tree media: mf_m3_decoder_probe == Streaming"},
        {"mf_video_mft_probe", "HEVC d3d11", "", nullptr, "D3D mode is M4"},
        {"mf_video_mft_probe", "HEVC main10", "", nullptr, "re-recorded over the in-tree media: mf_m3_decoder_probe == Streaming"},
        {"mf_video_mft_probe", "Deferred faulting calls", "", "MfVideoDecoderTypes.MessagesInEveryState/x64",
         nullptr},  // the deviation (S_OK) is asserted there
        // mf_m3_decoder_probe
        {"mf_m3_decoder_probe", "Media", "stream h264", "MfVideoDecoderStreaming.MediaIsTheRecordedStructure/x64", nullptr},
        {"mf_m3_decoder_probe", "Media", "stream hevc", "MfVideoDecoderStreaming.MediaIsTheRecordedStructure/x64", nullptr},
        {"mf_m3_decoder_probe", "Media", "stream ", "MfAudioDecoders.MediaIsTheRecordedStructure/x64", nullptr},
        {"mf_m3_decoder_probe", "Streaming", "", "MfVideoDecoderStreaming.ReplayM3StreamingLoops/x64", nullptr},
        {"mf_m3_decoder_probe", "Streaming", "H264 COMMAND", "MfVideoDecoderStreaming.DrainAndFlushRows/x64", nullptr},
        {"mf_m3_decoder_probe", "Streaming", "HEVC COMMAND", "MfVideoDecoderStreaming.DrainAndFlushRows/x64", nullptr},
        {"mf_m3_decoder_probe", "Streaming", "H264 change", nullptr,
         "stream-change loop rows: replayed as == Stream change details (h264_change / hevc_change)"},
        {"mf_m3_decoder_probe", "Streaming", "HEVC change", nullptr,
         "stream-change loop rows: replayed as == Stream change details (h264_change / hevc_change)"},
        {"mf_m3_decoder_probe", "Streaming", "H264 b ", nullptr, "drain/flush over h264_b: the h264_a loop owns the rule"},
        {"mf_m3_decoder_probe", "Streaming", "HEVC b ", nullptr, "drain/flush over hevc_b: the hevc_a loop owns the rule"},
        {"mf_m3_decoder_probe", "Streaming", "HEVC main10", nullptr, "replayed as == Stream change details / Output subtypes hevc_main10"},
        {"mf_m3_decoder_probe", "Stream change details", "", "MfVideoDecoderStreaming.StreamChangeDetails/x64", nullptr},
        {"mf_m3_decoder_probe", "Queue depth", "", "MfVideoDecoderStreaming.QueueDepthRows/x64", nullptr},
        {"mf_m3_decoder_probe", "Queue depth", "H264 h264_a low-latency", nullptr, "decoder worker timing on Windows (8 or 9 across runs)"},
        {"mf_m3_decoder_probe", "Change on equal size", "", "MfVideoDecoderStreaming.ChangeOnEqualSizeRows/x64", nullptr},
        {"mf_m3_decoder_probe", "Output subtypes", "", "MfVideoDecoderStreaming.OutputSubtypes/x64", nullptr},
        {"mf_m3_decoder_probe", "Output buffers", "", "MfVideoDecoderBuffers.OutputBufferRows/x64", nullptr},
        {"mf_m3_decoder_probe", "Input buffers", "", "MfVideoDecoderStreaming.InputBufferCases/x64", nullptr},
        {"mf_m3_decoder_probe", "Input buffers", "H264 sequence header", nullptr,
         "both decoders ignore MF_MT_MPEG_SEQUENCE_HEADER (frames=0); Vitreo never passes it to the decoder either"},
        {"mf_m3_decoder_probe", "Input buffers", "HEVC sequence header", nullptr,
         "both decoders ignore MF_MT_MPEG_SEQUENCE_HEADER (frames=0); Vitreo never passes it to the decoder either"},
        {"mf_m3_decoder_probe", "Input buffers", "H264 discontinuity on AU 6", nullptr,
         "Windows flags a later output than the picture of AU 6 (decoder pipeline placement)"},
        {"mf_m3_decoder_probe", "Input buffers", "HEVC discontinuity on AU 6", nullptr, "HEVC sets no Discontinuity attribute"},
        {"mf_m3_decoder_probe", "Corrupt input", "", nullptr, "decoder-specific error concealment inside a damaged GOP"},
        {"mf_m3_decoder_probe", "Corrupt input", "H264 garbage as AU 0", "MfVideoDecoderStreaming.GarbageAuThenKeyRecovers/x64", nullptr},
        {"mf_m3_decoder_probe", "Corrupt input", "HEVC garbage as AU 0", "MfVideoDecoderStreaming.GarbageAuThenKeyRecovers/x64", nullptr},
        {"mf_m3_decoder_probe", "Limits", "", "MfVideoDecoderTypes.SetInputTypeCases/x64", nullptr},
        {"mf_m3_decoder_probe", "CodecAPI", "", "MfVideoDecoderControls.CodecApiM3Rows/x64", nullptr},
        {"mf_m3_decoder_probe", "Companions", "", "MfVideoDecoderControls.QualityRealTimeAndServiceRows/x64", nullptr},
        {"mf_m3_decoder_probe", "D3D manager calls", "", "MfVideoDecoderControls.D3DManagerCallSequence/x64", nullptr},
        {"mf_m3_decoder_probe", "D3D manager calls", "H264 unconfigured after", nullptr, "stream infos: owned by StateMachineRows"},
        {"mf_m3_decoder_probe", "D3D manager calls", "H264 input set after", nullptr, "stream infos: owned by StateMachineRows"},
        {"mf_m3_decoder_probe", "D3D manager calls", "HEVC unconfigured after", nullptr, "stream infos: owned by StateMachineRows"},
        {"mf_m3_decoder_probe", "D3D manager calls", "HEVC input set after", nullptr, "stream infos: owned by StateMachineRows"},
        // mf_audio_mft_probe (M0) and the audio sections of mf_m3_decoder_probe:
        // each whole section is rebuilt and compared line by line.
        {"mf_audio_mft_probe", "AAC identity", "AAC CoCreateInstance", nullptr, "COM class activation is M7 (DllGetClassObject)"},
        {"mf_audio_mft_probe", "AAC identity", "AAC Activate", "MfBuiltinDecoders.ActivationIdentityRows/x64", nullptr},
        {"mf_audio_mft_probe", "AAC identity", "AAC DetachObject", "MfBuiltinDecoders.ActivationIdentityRows/x64", nullptr},
        {"mf_audio_mft_probe", "AAC identity", "AAC ShutdownObject", "MfBuiltinDecoders.ActivationIdentityRows/x64", nullptr},
        {"mf_audio_mft_probe", "AAC identity", "", "MfAudioDecoders.IdentityAndShape/x64", nullptr},
        {"mf_audio_mft_probe", "AAC types", "", "MfAudioDecoders.TypesRows/x64", nullptr},
        {"mf_audio_mft_probe", "AAC state machine", "", "MfAudioDecoders.StateMachineRows/x64", nullptr},
        {"mf_audio_mft_probe", "AAC messages", "", "MfAudioDecoders.MessagesRows/x64", nullptr},
        {"mf_audio_mft_probe", "AAC streaming", "", "MfAudioDecoders.StreamingRowsM0/x64", nullptr},
        {"mf_audio_mft_probe", "AAC drain flush", "", "MfAudioDecoders.DrainFlushRowsM0/x64", nullptr},
        {"mf_audio_mft_probe", "MP3 identity", "MP3 CoCreateInstance", nullptr, "COM class activation is M7 (DllGetClassObject)"},
        {"mf_audio_mft_probe", "MP3 identity", "MP3 Activate", "MfBuiltinDecoders.ActivationIdentityRows/x64", nullptr},
        {"mf_audio_mft_probe", "MP3 identity", "MP3 DetachObject", "MfBuiltinDecoders.ActivationIdentityRows/x64", nullptr},
        {"mf_audio_mft_probe", "MP3 identity", "MP3 ShutdownObject", "MfBuiltinDecoders.ActivationIdentityRows/x64", nullptr},
        {"mf_audio_mft_probe", "MP3 identity", "", "MfAudioDecoders.IdentityAndShape/x64", nullptr},
        {"mf_audio_mft_probe", "MP3 types", "", "MfAudioDecoders.TypesRows/x64", nullptr},
        {"mf_audio_mft_probe", "MP3 state machine", "", "MfAudioDecoders.StateMachineRows/x64", nullptr},
        {"mf_audio_mft_probe", "MP3 messages", "", "MfAudioDecoders.MessagesRows/x64", nullptr},
        {"mf_audio_mft_probe", "MP3 streaming", "", "MfAudioDecoders.StreamingRowsM0/x64", nullptr},
        {"mf_audio_mft_probe", "MP3 drain flush", "", "MfAudioDecoders.DrainFlushRowsM0/x64", nullptr},
        {"mf_m3_decoder_probe", "MPEG audio", "MPEG decoder clsid", nullptr, "enumeration: the M2 catalogue sweep (MfTransformCatalogue)"},
        {"mf_m3_decoder_probe", "MPEG audio", "MPEG CoCreateInstance", nullptr, "COM class activation is M7 (DllGetClassObject)"},
        {"mf_m3_decoder_probe", "MPEG identity", "MPEG CoCreateInstance", nullptr, "COM class activation is M7 (DllGetClassObject)"},
        {"mf_m3_decoder_probe", "MPEG identity", "MPEG Activate", "MfBuiltinDecoders.ActivationIdentityRows/x64", nullptr},
        {"mf_m3_decoder_probe", "MPEG identity", "MPEG DetachObject", "MfBuiltinDecoders.ActivationIdentityRows/x64", nullptr},
        {"mf_m3_decoder_probe", "MPEG identity", "MPEG ShutdownObject", "MfBuiltinDecoders.ActivationIdentityRows/x64", nullptr},
        {"mf_m3_decoder_probe", "MPEG identity", "", "MfAudioDecoders.IdentityAndShape/x64", nullptr},
        {"mf_m3_decoder_probe", "MPEG types", "", "MfAudioDecoders.TypesRows/x64", nullptr},
        {"mf_m3_decoder_probe", "MPEG state machine", "", "MfAudioDecoders.StateMachineRows/x64", nullptr},
        {"mf_m3_decoder_probe", "MPEG messages", "", "MfAudioDecoders.MessagesRows/x64", nullptr},
        {"mf_m3_decoder_probe", "MPEG streaming", "", "MfAudioDecoders.MpegAudioRows/x64", nullptr},
        {"mf_m3_decoder_probe", "MPEG drain flush", "", "MfAudioDecoders.MpegAudioRows/x64", nullptr},
        {"mf_m3_decoder_probe", "AAC more", "", "MfAudioDecoders.AacMoreRows/x64", nullptr},
        {"mf_m3_decoder_probe", "MP3 more", "", "MfMp3MediaObject.EveryRecordedRow/x64", nullptr},
        // mf_m3_fix1_probe: input holding, the DMO face's flags.
        {"mf_m3_fix1_probe", "Input holding", "", "MfInputHolding.AacAndMp3Rows/x64", nullptr},
        {"mf_m3_fix1_probe", "MP3 DMO holding and flags", "", "MfInputHolding.Mp3DmoRows/x64", nullptr},
        {"mf_m3_fix1_probe", "MPEG input holding", "", "MfInputHolding.MpegRows/x64", nullptr},
        {"mf_m3_fix1_probe", "MPEG input holding", "MPEG refs ProcessInput AU 2 after SetInputType", nullptr,
         "known deviation: queued MPEG input is dropped at SetInputType"},
        {"mf_m3_fix1_probe", "MPEG input holding", "MPEG refs ProcessInput AU 2 before release", nullptr,
         "known deviation: queued MPEG input is dropped at SetInputType"},
        {"mf_m3_fix1_probe", "MPEG input holding", "MPEG more ProcessInput mp2_24m AU 0", nullptr,
         "known deviation: queued MPEG input is dropped at SetInputType"},
        {"mf_m3_fix1_probe", "MPEG input holding", "MPEG more pull 0 after the type change", nullptr,
         "known deviation: no MF_E_TRANSFORM_STREAM_CHANGE for queued MPEG input of another format"},
    };
    return k;
}

bool test_exists(const std::string& full) {
    const auto* ut = ::testing::UnitTest::GetInstance();
    const usize dot = full.find('.');
    for (int i = 0; i < ut->total_test_suite_count(); ++i) {
        const auto* s = ut->GetTestSuite(i);
        // TEST_P suites are named "<prefix>/Suite" or "Suite" with an empty prefix.
        const std::string sn = s->name();
        if (sn != full.substr(0, dot) && sn != "/" + full.substr(0, dot)) continue;
        for (int j = 0; j < s->total_test_count(); ++j)
            if (s->GetTestInfo(j)->name() == full.substr(dot + 1)) return true;
    }
    return false;
}

TEST(MfM3Replay, EveryRecordedRowHasAnOwner) {
    for (const auto& o : owners()) {
        if (o.test) EXPECT_TRUE(test_exists(o.test)) << o.test;
        else EXPECT_NE(o.reason, nullptr);
    }
    usize rows = 0, owned = 0, excused = 0;
    for (const char* probe : {"mf_video_mft_probe", "mf_audio_mft_probe", "mf_m3_decoder_probe", "mf_m3_fix1_probe"}) {
        for (int bits : {64, 32}) {
            const std::string path = std::string(VITREO_ORACLE_PROBE_DIR) + "/" + probe + std::to_string(bits) + ".expected";
            std::ifstream in(path, std::ios::binary);
            ASSERT_TRUE(in.good()) << path;
            std::string line, section;
            while (std::getline(in, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.rfind("== ", 0) == 0) {
                    section = line.substr(3);
                    continue;
                }
                if (section == "Environment" || line.rfind("bits:", 0) == 0) continue;
                if (section == "Enumeration video" || section == "Enumeration audio") continue;  // M2's sweep
                const bool decoder = section.rfind("H264", 0) == 0 || section.rfind("HEVC", 0) == 0 ||
                                     section.rfind("AAC", 0) == 0 || section.rfind("MP3", 0) == 0 ||
                                     section == "Deferred faulting calls" || std::string(probe) == "mf_m3_decoder_probe" ||
                                     std::string(probe) == "mf_m3_fix1_probe";
                if (!decoder) continue;
                ++rows;
                const Owner* best = nullptr;
                for (const auto& o : owners()) {
                    if (probe != std::string(o.file) || section != o.section || line.rfind(o.prefix, 0) != 0) continue;
                    if (!best || std::string(o.prefix).size() > std::string(best->prefix).size()) best = &o;
                }
                EXPECT_NE(best, nullptr) << probe << bits << " [" << section << "]: no owner for '" << line << "'";
                if (best && best->test) ++owned;
                else if (best) ++excused;
            }
        }
    }
    EXPECT_GT(rows, 5000u);
    EXPECT_GT(owned, excused);
}

}  // namespace
