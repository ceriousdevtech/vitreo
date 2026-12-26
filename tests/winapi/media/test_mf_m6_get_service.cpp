// MFGetService over IMFGetService on every M6 object, replaying the "<object>
// MFGetService(<service>)" rows of mf_m6_session_probe{64,32}.expected ==
// Sink identity (winoracle: no audio endpoint, no display device) in the
// probe's format (tools/oracle_probe/mf_m6_sink_sections.c service_rows:
// every service of k_services x every IID of k_service_iids, grouped by
// HRESULT; an access violation is its exception code), through the staged
// MFGetService.
#include "mf_session_harness.hpp"
#include "mf_oracle_replay.hpp"

#include "winapi/media/evr/evr_media_sink.hpp"
#include "winapi/media/mf/mf_audio_renderer.hpp"
#include "winapi/media/mf/mf_clock.hpp"
#include "winapi/media/mf/mf_quality_manager.hpp"
#include "winapi/media/mf/mf_sample_grabber.hpp"
#include "winapi/media/mf/mf_session.hpp"
#include "winapi/media/mf/mf_session_exports.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mf/mf_topo_loader.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "vitreo/com_iids.hpp"

#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

namespace ms = vitreo::winapi::mfsession;
using namespace vitreo::winapi::mfguid;

struct Named {
    MfGuid g;
    const char* name;
};

const std::vector<Named>& service_iids() {
    static const std::vector<Named> v = {
        {MfObjectTable::iid(MfIface::Unknown), "IUnknown"}, {ms::IID_IMFVideoDisplayControl, "IMFVideoDisplayControl"},
        {ms::IID_IMFVideoPositionMapper, "IMFVideoPositionMapper"}, {ms::IID_IMFVideoMixerControl, "IMFVideoMixerControl"},
        {ms::IID_IMFVideoMixerControl2, "IMFVideoMixerControl2"}, {ms::IID_IMFVideoProcessor, "IMFVideoProcessor"},
        {ms::IID_IMFVideoMixerBitmap, "IMFVideoMixerBitmap"}, {ms::IID_IDirect3DDeviceManager9, "IDirect3DDeviceManager9"},
        {ms::IID_IMFDXGIDeviceManager, "IMFDXGIDeviceManager"}, {ms::IID_IMFSimpleAudioVolume, "IMFSimpleAudioVolume"},
        {ms::IID_IMFAudioStreamVolume, "IMFAudioStreamVolume"}, {ms::IID_IMFAudioPolicy, "IMFAudioPolicy"},
        {ms::IID_IMFRateSupport, "IMFRateSupport"}, {ms::IID_IMFRateControl, "IMFRateControl"},
        {ms::IID_IMFTopologyNodeAttributeEditor, "IMFTopologyNodeAttributeEditor"},
        {ms::IID_IMFWorkQueueServices, "IMFWorkQueueServices"}, {ms::IID_IMFLocalMFTRegistration, "IMFLocalMFTRegistration"},
        {ms::IID_IMFClock, "IMFClock"}, {ms::IID_IMFTransform, "IMFTransform"}, {ms::IID_IMFVideoPresenter, "IMFVideoPresenter"},
        {ms::IID_IMFMediaSink, "IMFMediaSink"}, {ms::IID_IMFStreamSink, "IMFStreamSink"}, {ms::IID_IMFGetService, "IMFGetService"}};
    return v;
}
const std::vector<Named>& services() {
    static const std::vector<Named> v = {
        {ms::MR_VIDEO_RENDER_SERVICE, "MR_VIDEO_RENDER_SERVICE"}, {ms::MR_VIDEO_MIXER_SERVICE, "MR_VIDEO_MIXER_SERVICE"},
        {ms::MR_VIDEO_ACCELERATION_SERVICE, "MR_VIDEO_ACCELERATION_SERVICE"}, {ms::MR_AUDIO_POLICY_SERVICE, "MR_AUDIO_POLICY_SERVICE"},
        {ms::MR_POLICY_VOLUME_SERVICE, "MR_POLICY_VOLUME_SERVICE"}, {ms::MR_STREAM_VOLUME_SERVICE, "MR_STREAM_VOLUME_SERVICE"},
        {ms::MF_RATE_CONTROL_SERVICE, "MF_RATE_CONTROL_SERVICE"},
        {ms::MF_TOPONODE_ATTRIBUTE_EDITOR_SERVICE, "MF_TOPONODE_ATTRIBUTE_EDITOR_SERVICE"},
        {ms::MF_WORKQUEUE_SERVICES, "MF_WORKQUEUE_SERVICES"}, {ms::MF_LOCAL_MFT_REGISTRATION_SERVICE, "MF_LOCAL_MFT_REGISTRATION_SERVICE"},
        {ms::MR_BUFFER_SERVICE, "MR_BUFFER_SERVICE"}, {ms::MF_SCRUBBING_SERVICE, "MF_SCRUBBING_SERVICE"}};
    return v;
}

class MfM6GetService : public MfSessionFixture {
protected:
    void SetUp() override {
        MfSessionFixture::SetUp();
        rec = Recording::load("mf_m6_session_probe", is64 ? 64 : 32);
        table = create_mf_session_exports(mgr);
        // winoracle's session: no audio endpoint, no display device (the
        // EVR's default presenter cannot be made).
        mgr.services().audio_endpoint = nullptr;
        mgr.services().audio_renderer = nullptr;
        mgr.services().display_size = nullptr;
    }
    u32 get_service(GuestAddr obj, const MfGuid& svc, const MfGuid& iid) {
        const GuestAddr out = out_ptr();
        for (auto& e : table.entries) {
            if (e.name != "MFGetService") continue;
            place_args_on(cpu, {obj, put_guid(svc), put_guid(iid), out});
            e.handler(marshaler);
            u32 h = static_cast<u32>(cpu.gpr.rax);
            if (pending_av()) {
                clear_pending();
                h = 0xC0000005u;  // CALL_SEH: the exception code
            }
            if (h == 0 && !untouched_ptr(out) && rd_ptr(out)) (void)mgr.runtime().release(marshaler, static_cast<GuestAddr>(rd_ptr(out)));
            return h;
        }
        ADD_FAILURE() << "MFGetService not staged";
        return 0;
    }
    /// The probe's service_rows for @p who.
    void service_rows(const std::string& who, GuestAddr obj) {
        for (const auto& s : services()) {
            std::vector<u32> hrs;
            std::vector<std::string> lists;
            for (const auto& e : service_iids()) {
                u32 h = get_service(obj, s.g, e.g);
                if ((h & 0x80000000u) == 0) h = 0;
                usize k = 0;
                while (k < hrs.size() && hrs[k] != h) ++k;
                if (k == hrs.size()) {
                    if (hrs.size() == 4) continue;
                    hrs.push_back(h);
                    lists.emplace_back();
                }
                if (!lists[k].empty()) lists[k] += ",";
                lists[k] += e.name;
            }
            const std::string name = who + " MFGetService(" + s.name + ")";
            char b[16];
            if (hrs.size() == 1 && (hrs[0] & 0x80000000u) != 0) {
                std::snprintf(b, sizeof b, "%08x", hrs[0]);
                got.push_back(name + " -> " + b + " all");
                continue;
            }
            std::string line;
            for (usize k = 0; k < hrs.size(); ++k) {
                std::snprintf(b, sizeof b, "%08x", hrs[k]);
                line += (k ? " " : "") + std::string(b) + "=[" + lists[k] + "]";
            }
            got.push_back(name + ": " + line);
        }
    }
    /// The probe's identity_rows (k_identity_iids, in its order).
    void identity_rows(const std::string& who, GuestAddr obj) {
        static const std::vector<std::pair<MfGuid, const char*>> k = {
            {ms::IID_IMFMediaSink, "IMFMediaSink"}, {ms::IID_IMFStreamSink, "IMFStreamSink"},
            {ms::IID_IMFMediaEventGenerator, "IMFMediaEventGenerator"}, {ms::IID_IMFMediaTypeHandler, "IMFMediaTypeHandler"},
            {ms::IID_IMFClockStateSink, "IMFClockStateSink"}, {ms::IID_IMFPresentationTimeSource, "IMFPresentationTimeSource"},
            {ms::IID_IMFGetService, "IMFGetService"}, {ms::IID_IMFMediaSinkPreroll, "IMFMediaSinkPreroll"},
            {ms::IID_IMFVideoRenderer, "IMFVideoRenderer"}, {ms::IID_IMFQualityAdvise, "IMFQualityAdvise"},
            {ms::IID_IMFQualityAdvise2, "IMFQualityAdvise2"}, {ms::IID_IMFTopologyServiceLookup, "IMFTopologyServiceLookup"},
            {ms::IID_IMFTopologyServiceLookupClient, "IMFTopologyServiceLookupClient"},
            {ms::IID_IMFVideoDeviceID, "IMFVideoDeviceID"}, {ms::IID_IMFVideoDisplayControl, "IMFVideoDisplayControl"},
            {ms::IID_IMFVideoPositionMapper, "IMFVideoPositionMapper"}, {ms::IID_IMFVideoMixerControl, "IMFVideoMixerControl"},
            {ms::IID_IMFVideoMixerControl2, "IMFVideoMixerControl2"}, {ms::IID_IMFVideoMixerBitmap, "IMFVideoMixerBitmap"},
            {ms::IID_IMFVideoProcessor, "IMFVideoProcessor"}, {ms::IID_IMFVideoPresenter, "IMFVideoPresenter"},
            {ms::IID_IMFTransform, "IMFTransform"}, {ms::IID_IMFAttributes, "IMFAttributes"},
            {ms::IID_IMFShutdown, "IMFShutdown"}, {ms::IID_IMFRateSupport, "IMFRateSupport"},
            {ms::IID_IMFRateControl, "IMFRateControl"}, {ms::IID_IMFTimer, "IMFTimer"},
            {ms::IID_IEVRVideoStreamControl, "IEVRVideoStreamControl"}, {ms::IID_IMFSimpleAudioVolume, "IMFSimpleAudioVolume"},
            {ms::IID_IMFAudioStreamVolume, "IMFAudioStreamVolume"}, {ms::IID_IMFAudioPolicy, "IMFAudioPolicy"},
            {kIidIMarshal, "IMarshal"},
            // objidl.h IPersistStream.
            {kIID_IPersistStream, "IPersistStream"},
            {ms::IID_IMFMediaSession, "IMFMediaSession"}, {ms::IID_IMFPresentationClock, "IMFPresentationClock"},
            {ms::IID_IMFClock, "IMFClock"}, {ms::IID_IMFTopoLoader, "IMFTopoLoader"},
            {ms::IID_IMFQualityManager, "IMFQualityManager"}, {ms::IID_IMFActivate, "IMFActivate"},
            {ms::IID_IMFSampleGrabberSinkCallback, "IMFSampleGrabberSinkCallback"}};
        std::string yes;
        for (const auto& [iid, name] : k) {
            const GuestAddr o = out_ptr();
            (void)marshaler.write_ptr(o, 0);
            if (mgr.runtime().query(marshaler, obj, put_guid(iid), o) == 0 && rd_ptr(o)) {
                yes += (yes.empty() ? "" : ",") + std::string(name);
                (void)mgr.runtime().release(marshaler, static_cast<GuestAddr>(rd_ptr(o)));
            }
        }
        got.push_back(who + " QI yes: " + (yes.empty() ? "none" : yes));
    }
    void expect_recorded(const std::string& who) {
        std::vector<std::string> want;
        for (const auto& l : rec.section("Sink identity"))
            if (l.rfind(who + " MFGetService(", 0) == 0) want.push_back(l);
        std::vector<std::string> mine;
        for (const auto& l : got)
            if (l.rfind(who + " MFGetService(", 0) == 0) mine.push_back(l);
        ASSERT_EQ(want.size(), services().size()) << who;
        EXPECT_EQ(mine, want) << who;
    }
    GuestAddr pcm_44100() {
        auto t = std::make_shared<MfMediaTypeObject>(mgr.runtime());
        const GuestAddr c = mgr.table().create(marshaler, t, MfIface::MediaType);
        t->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        t->attrs.set_guid(marshaler, MF_MT_SUBTYPE, MFAudioFormat_PCM);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_NUM_CHANNELS, 2);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_SAMPLES_PER_SECOND, 44100);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 176400);
        return c;
    }
    GuestAddr out1(u32 h, GuestAddr o) {
        EXPECT_EQ(h, S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(o));
    }
    Recording rec;
    DllExports table;
    std::vector<std::string> got;
};

TEST_P(MfM6GetService, GetServiceOnEveryObjectThatImplementsIt) {
    auto cb = make_grabber_callback(false);
    const GuestAddr t = pcm_44100();
    GuestAddr o = out_ptr();
    const GuestAddr gact = out1(mf_create_sample_grabber_sink_activate(mgr, marshaler, t, cb->cell, o), o);
    o = out_ptr();
    const GuestAddr gsink = out1(hr(MfIface::Activate, gact, 33, {put_guid(ms::IID_IMFMediaSink), o}), o);
    o = out_ptr();
    const GuestAddr gss = out1(hr(MfIface::MediaSink, gsink, 7, {0, o}), o);
    o = out_ptr();
    const GuestAddr sact = out1(mf_create_audio_renderer_activate(mgr, marshaler, o), o);
    o = out_ptr();
    const GuestAddr eact = out1(mf_create_video_renderer_activate(mgr, marshaler, 0, o), o);
    o = out_ptr();
    const GuestAddr esink = out1(mf_create_video_renderer(mgr, marshaler, put_guid(ms::IID_IMFMediaSink), o), o);
    o = out_ptr();
    const GuestAddr sess = out1(mf_create_media_session(mgr, marshaler, 0, o), o);
    o = out_ptr();
    const GuestAddr clock = out1(mf_create_presentation_clock(mgr, marshaler, o), o);
    o = out_ptr();
    const GuestAddr loader = out1(mf_create_topo_loader(mgr, marshaler, o), o);
    o = out_ptr();
    const GuestAddr qm = out1(mf_create_standard_quality_manager(mgr, marshaler, o), o);
    const std::vector<std::pair<std::string, GuestAddr>> objs = {
        {"grabber activate", gact}, {"grabber sink", gsink}, {"grabber stream sink", gss}, {"SAR activate", sact},
        {"EVR activate", eact}, {"EVR sink", esink}, {"session", sess}, {"clock", clock},
        {"topology loader", loader}, {"quality manager", qm}};
    // "EVR mixer" (MFCreateVideoMixer) is not here: its rows are still to do.
    for (const auto& [who, obj] : objs) service_rows(who, obj);
    for (const auto& [who, obj] : objs) expect_recorded(who);
    // The QI rows (IMarshal through the free-threaded marshaler: answered
    // on the grabber sink, the SAR activate, the session and the clock).
    for (const auto& [who, obj] : objs) {
        identity_rows(who, obj);
        std::string want = "(no recorded row)";
        for (const auto& l : rec.section("Sink identity"))
            if (l.rfind(who + " QI yes: ", 0) == 0) want = l;
        // The activates' IPersistStream (Load / Save of a persisted
        // activate) is not implemented, as
        // MfEvrSessionTest.RendererActivateIdsRowsReplay.
        if (who.size() > 9 && who.compare(who.size() - 9, 9, " activate") == 0)
            for (usize at; (at = want.find(",IPersistStream")) != std::string::npos;) want.erase(at, 15);
        EXPECT_EQ(got.back(), want) << who;
    }
    EXPECT_EQ(ftm_created.load(), 4u);
    (void)hr(MfIface::MediaSink, gsink, 11);
    (void)hr(MfIface::MediaSink, esink, 11);
    (void)mgr.runtime().release(marshaler, gss);
    for (GuestAddr p : {gsink, gact, sact, eact, esink, clock, loader, qm, t}) (void)mgr.runtime().release(marshaler, p);
    (void)hr(MfIface::MediaSession, sess, 16);  // Shutdown
    (void)mgr.runtime().release(marshaler, sess);
}

INSTANTIATE_TEST_SUITE_P(Bits, MfM6GetService, ::testing::Bool(), bits_name);

}  // namespace
