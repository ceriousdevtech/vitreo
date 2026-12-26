// The Streaming Audio Renderer, replaying mf_m6_session_probe{64,32}.expected
// sections == SAR (winoracle-gpu: an 8-channel 48 kHz endpoint, nothing
// played) and == SAR no endpoint (winoracle) in the probe's order
// (tools/oracle_probe/mf_m6_sar_sections.c section_sar), then the host end
// (the push voice) with a fake device.
#include "mf_session_harness.hpp"
#include "vitreo/com_iids.hpp"
#include "mf_oracle_replay.hpp"

#include "winapi/media/mf/mf_audio_renderer.hpp"
#include "winapi/media/mf/mf_clock.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_events.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"

#include <atomic>
#include <cmath>
#include <map>
#include <string>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

namespace ms = vitreo::winapi::mfsession;
using namespace vitreo::winapi::mfguid;
constexpr u32 kNoWait = 1;
// IMFMediaSink (mfidl.h).
enum : u32 { GetCharacteristics = 3, AddStreamSink, RemoveStreamSink, GetStreamSinkCount, GetStreamSinkByIndex,
             GetStreamSinkById, SetPresentationClock, GetPresentationClock, SinkShutdown };
enum : u32 { SsGetEvent = 3, SsGetMediaSink = 7, SsGetIdentifier = 8, SsGetMediaTypeHandler = 9, SsProcessSample = 10,
             SsPlaceMarker = 11, SsFlush = 12 };
enum : u32 { HIsSupported = 3, HGetCount = 4, HGetByIndex = 5, HSetCurrent = 6, HGetCurrent = 7, HGetMajor = 8 };
enum : u32 { ActivateObject = 33, ShutdownObject = 34, DetachObject = 35, GetCount = 30 };
// IMFSimpleAudioVolume 3-6; IMFAudioStreamVolume 3-7; IMFRateSupport 3-5;
// IMFPresentationTimeSource (IMFClock 3-7, GetUnderlyingClock 8);
// IMFAudioPolicy 3-8.
enum : u32 { SetMaster = 3, GetMaster, SetMute, GetMute };
enum : u32 { GetChCount = 3, SetChVol, GetChVol, SetAll, GetAll };
enum : u32 { Slowest = 3, Fastest, IsRate };
enum : u32 { TsChars = 3, TsCorrelated, TsContinuity, TsState, TsProps, TsUnderlying };
enum : u32 { PolSetGroup = 3, PolGetGroup, PolSetName, PolGetName, PolSetIcon, PolGetIcon };

constexpr char16_t kEndpointId[] = u"Vitreo.Test.Render";
constexpr u32 kMask71 = 0x63F, kMask51 = 0x3F, kMaskStereo = 0x3;

class MfAudioRendererTest : public MfSessionFixture {
protected:
    void SetUp() override {
        MfSessionFixture::SetUp();
        rec = Recording::load("mf_m6_session_probe", is64 ? 64 : 32);
        attach_device(true);
    }
    /// The recorded endpoint (winoracle-gpu's mix format) or none.
    void attach_device(bool present) {
        auto& s = mgr.runtime().services;
        if (!present) {
            s.audio_endpoint = nullptr;
            s.audio_renderer = nullptr;
            return;
        }
        s.audio_endpoint = [](MfPlatServices::AudioEndpoint& ep) {
            ep.id = kEndpointId;
            ep.mix.sample_rate = 48000;
            ep.mix.channels = 8;
            ep.mix.bits_per_sample = 32;
            ep.mix.float_samples = true;
            ep.mix.channel_mask = kMask71;
            return true;
        };
        s.audio_renderer = [this] { return &device; };
    }

    GuestAddr attrs_with(std::vector<MfAttributeStore::Item> items) {
        auto a = std::make_shared<MfAttributeObject>(mgr.runtime());
        const GuestAddr cell = mgr.table().create(marshaler, a, MfIface::Attributes);
        for (auto& it : items) a->attrs.set(marshaler, it);
        return cell;
    }
    static MfAttributeStore::Item u32_item(const MfGuid& k, u32 v) {
        MfAttributeStore::Item i;
        i.key = k;
        i.vt = kVtUi4;
        i.u32v = v;
        return i;
    }
    static MfAttributeStore::Item str_item(const MfGuid& k, std::u16string v) {
        MfAttributeStore::Item i;
        i.key = k;
        i.vt = kVtLpwstr;
        i.str = std::move(v);
        return i;
    }
    static MfAttributeStore::Item guid_item(const MfGuid& k, const MfGuid& v) {
        MfAttributeStore::Item i;
        i.key = k;
        i.vt = kVtClsid;
        i.guid = v;
        return i;
    }
    /// "sar create <what>" with @p items (no attributes at all for nullopt).
    GuestAddr create(const std::string& what, std::optional<std::vector<MfAttributeStore::Item>> items) {
        const GuestAddr attrs = items ? attrs_with(*items) : 0;
        const GuestAddr out = out_ptr();
        const u32 h = mf_create_audio_renderer(mgr, marshaler, attrs, out);
        const GuestAddr s = static_cast<GuestAddr>(rd_ptr(out));
        T("sar create " + what, h, s ? "sink" : "NULL");
        if (attrs) (void)mgr.table().release(marshaler, attrs);
        return s;
    }
    void destroy(GuestAddr s) {
        if (!s) return;
        (void)hr(MfIface::MediaSink, s, SinkShutdown);
        (void)mgr.table().release(marshaler, s);
    }
    GuestAddr nopersist() {
        const GuestAddr a = attrs_with({u32_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_FLAGS,
                                                 ms::kMF_AUDIO_RENDERER_ATTRIBUTE_FLAGS_NOPERSIST)});
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mf_create_audio_renderer(mgr, marshaler, a, out), S_OK_HR);
        (void)mgr.table().release(marshaler, a);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    GuestAddr stream_of(GuestAddr sink) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(hr(MfIface::MediaSink, sink, GetStreamSinkByIndex, {0, out}), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    GuestAddr handler_of(GuestAddr ss) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(hr(MfIface::StreamSink, ss, SsGetMediaTypeHandler, {out}), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    /// IMFGetService::GetService on @p obj (an @p iface cell).
    u32 svc(MfIface iface, GuestAddr obj, const MfGuid& service, const MfGuid& iid, GuestAddr out) {
        auto [hq, gs] = qi(iface, obj, ms::IID_IMFGetService);
        EXPECT_EQ(hq, S_OK_HR);
        if (hq != S_OK_HR) return hq;
        const u32 h = hr(MfIface::GetService, gs, 3, {put_guid(service), put_guid(iid), out});
        (void)mgr.table().release(marshaler, gs);
        return h;
    }
    bool qi_yes(MfIface iface, GuestAddr obj, const MfGuid& iid) {
        auto [h, p] = qi(iface, obj, iid);
        if (h == 0 && p) (void)mgr.table().release(marshaler, p);
        return h == 0;
    }
    /// A float argument: in xmm<index> on x64, its bits in the stack slot on x86.
    u32 hr_f(MfIface iface, GuestAddr self, u32 slot, std::vector<u64> args, usize float_arg, float v) {
        u32 bits = 0;
        std::memcpy(&bits, &v, 4);
        args[float_arg - 1] = bits;
        cpu.sse.xmm[float_arg].u32_[0] = bits;
        return hr(iface, self, slot, std::move(args));
    }
    float rdf(GuestAddr at) {
        const u32 b = rd32(at);
        float f = 0;
        std::memcpy(&f, &b, 4);
        return f;
    }
    GuestAddr put_f(float v) {
        const GuestAddr at = alloc(4);
        u32 b = 0;
        std::memcpy(&b, &v, 4);
        EXPECT_TRUE(memory.write_u32(at, b).is_ok());
        return at;
    }
    std::string f3(float v) {
        char b[32];
        std::snprintf(b, sizeof b, "%.3f", static_cast<double>(v));
        return b;
    }
    /// The probe's sar_pcm (MFInitMediaTypeFromWaveFormatEx of a
    /// WAVEFORMATEX / WAVEFORMATEXTENSIBLE).
    GuestAddr pcm_type(const MfGuid& sub, u32 rate, u32 ch, u32 bits, bool ext, u32 mask) {
        auto t = std::make_shared<MfMediaTypeObject>(mgr.runtime());
        const GuestAddr cell = mgr.table().create(marshaler, t, MfIface::MediaType);
        t->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        t->attrs.set_guid(marshaler, MF_MT_SUBTYPE, sub);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_NUM_CHANNELS, ch);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_BLOCK_ALIGNMENT, ch * bits / 8);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_AVG_BYTES_PER_SECOND, rate * ch * bits / 8);
        t->attrs.set_u32(marshaler, MF_MT_AUDIO_BITS_PER_SAMPLE, bits);
        t->attrs.set_u32(marshaler, MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
        if (ext) {
            t->attrs.set_u32(marshaler, MF_MT_AUDIO_VALID_BITS_PER_SAMPLE, bits);
            t->attrs.set_u32(marshaler, MF_MT_AUDIO_CHANNEL_MASK, mask);
        }
        return cell;
    }
    GuestAddr bare_type(std::vector<std::pair<MfGuid, MfGuid>> guids, std::vector<std::pair<MfGuid, u32>> u32s = {}) {
        auto t = std::make_shared<MfMediaTypeObject>(mgr.runtime());
        const GuestAddr cell = mgr.table().create(marshaler, t, MfIface::MediaType);
        for (auto& [k, v] : guids) t->attrs.set_guid(marshaler, k, v);
        for (auto& [k, v] : u32s) t->attrs.set_u32(marshaler, k, v);
        return cell;
    }

    std::string events(GuestAddr ss, int* requests, std::string* ext = nullptr) {
        std::string out;
        int n = 0;
        for (int i = 0; i < 64; ++i) {
            const GuestAddr p = out_ptr();
            if (hr(MfIface::StreamSink, ss, SsGetEvent, {kNoWait, p}) != S_OK_HR) break;
            const GuestAddr ev = static_cast<GuestAddr>(rd_ptr(p));
            auto e = mgr.table().find_as<MfMediaEventObject>(ev);
            if (e->type() == ms::kMEStreamSinkRequestSample) {
                ++n;
            } else {
                static const std::map<u32, std::string> names = {
                    {ms::kMEExtendedType, "MEExtendedType"}, {ms::kMEStreamSinkStarted, "MEStreamSinkStarted"},
                    {ms::kMEStreamSinkStopped, "MEStreamSinkStopped"}, {ms::kMEStreamSinkPaused, "MEStreamSinkPaused"},
                    {ms::kMEStreamSinkMarker, "MEStreamSinkMarker"}, {ms::kMEStreamSinkPrerolled, "MEStreamSinkPrerolled"},
                    {ms::kMEError, "MEError"}};
                char b[24];
                std::snprintf(b, sizeof b, "(%08x)", e->status());
                if (!out.empty()) out += ",";
                out += (names.count(e->type()) ? names.at(e->type()) : std::to_string(e->type())) + b;
                if (ext && e->type() == ms::kMEExtendedType) {
                    const bool endpoint = e->value().vt == kVtLpwstr && e->value().str == kEndpointId;
                    *ext = e->ext_type() == mf_guid(0x02e7187d, 0x0087, 0x437e, 0xa2, 0x7f, 0xcf, 0x5a, 0xdc, 0xcd,
                                                    0x31, 0x12) && endpoint ? "id+endpoint" : "other";
                }
            }
            (void)mgr.table().release(marshaler, ev);
        }
        if (requests) *requests = n;
        return out.empty() ? "none" : out;
    }
    void E(const std::string& what, GuestAddr ss) {
        int n = 0;
        const std::string others = events(ss, &n);
        F("sar events " + what, "requests=" + std::to_string(n) + " others=" + others);
    }

    void T(const std::string& name, u32 got) {
        const Row r = rec.row(name, sec);
        EXPECT_EQ(got, r.hr) << r.line;
    }
    void T(const std::string& name, u32 got, const std::string& rest) {
        const Row r = rec.row(name, sec);
        EXPECT_EQ(got, r.hr) << r.line;
        EXPECT_EQ(rest, r.rest) << r.line;
    }
    void F(const std::string& name, const std::string& value) {
        for (const auto& l : rec.section(sec)) {
            if (l.rfind(name + ": ", 0) == 0) {
                EXPECT_EQ(value, l.substr(name.size() + 2)) << l;
                return;
            }
        }
        ADD_FAILURE() << "no recorded fact '" << name << "' in " << sec;
    }
    std::string recorded(const std::string& name) {
        for (const auto& l : rec.section(sec))
            if (l.rfind(name + " -> ", 0) == 0) return l;
        return {};
    }

    void volume_rows(const std::string& tag, GuestAddr sink) {
        const GuestAddr sv_out = out_ptr(), st_out = out_ptr();
        ASSERT_EQ(svc(MfIface::MediaSink, sink, ms::MR_POLICY_VOLUME_SERVICE, ms::IID_IMFSimpleAudioVolume, sv_out), S_OK_HR);
        ASSERT_EQ(svc(MfIface::MediaSink, sink, ms::MR_STREAM_VOLUME_SERVICE, ms::IID_IMFAudioStreamVolume, st_out), S_OK_HR);
        const GuestAddr v = static_cast<GuestAddr>(rd_ptr(sv_out)), sv = static_cast<GuestAddr>(rd_ptr(st_out));
        GuestAddr p = alloc(4);
        T(tag + " GetMasterVolume default", hr(MfIface::SimpleAudioVolume, v, GetMaster, {p}), f3(rdf(p)));
        p = alloc(4);
        T(tag + " GetMute default", hr(MfIface::SimpleAudioVolume, v, GetMute, {p}), std::to_string(rd32(p)));
        for (float x : {0.0f, 0.5f, 1.0f, 1.5f, -0.1f}) {
            char n[64];
            std::snprintf(n, sizeof n, "%s SetMasterVolume(%.2f)", tag.c_str(), static_cast<double>(x));
            const u32 h = hr_f(MfIface::SimpleAudioVolume, v, SetMaster, {0}, 1, x);
            p = alloc(4);
            const u32 g = hr(MfIface::SimpleAudioVolume, v, GetMaster, {p});
            char rest[64];
            std::snprintf(rest, sizeof rest, "get -> %08x %s", g, f3(rdf(p)).c_str());
            T(n, h, rest);
        }
        T(tag + " SetMute(TRUE)", hr(MfIface::SimpleAudioVolume, v, SetMute, {1}));
        p = alloc(4);
        T(tag + " GetMute after", hr(MfIface::SimpleAudioVolume, v, GetMute, {p}), std::to_string(rd32(p)));
        T(tag + " SetMute(2)", hr(MfIface::SimpleAudioVolume, v, SetMute, {2}));
        p = alloc(4);
        T(tag + " GetMute after 2", hr(MfIface::SimpleAudioVolume, v, GetMute, {p}), std::to_string(rd32(p)));
        T(tag + " SetMute(FALSE)", hr(MfIface::SimpleAudioVolume, v, SetMute, {0}));
        T(tag + " GetMasterVolume(NULL)", hr(MfIface::SimpleAudioVolume, v, GetMaster, {0}));
        T(tag + " SetMasterVolume(1)", hr_f(MfIface::SimpleAudioVolume, v, SetMaster, {0}, 1, 1.0f));
        p = alloc(4);
        T(tag + " GetChannelCount", hr(MfIface::AudioStreamVolume, sv, GetChCount, {p}), std::to_string(rd32(p)));
        const u32 n = rd32(p);
        GuestAddr f = put_f(-9.0f);
        T(tag + " GetChannelVolume(0)", hr(MfIface::AudioStreamVolume, sv, GetChVol, {0, f}), f3(rdf(f)));
        T(tag + " GetChannelVolume(count)", hr(MfIface::AudioStreamVolume, sv, GetChVol, {n, put_f(0)}));
        T(tag + " SetChannelVolume(0, 0.25)", hr_f(MfIface::AudioStreamVolume, sv, SetChVol, {0, 0}, 2, 0.25f));
        f = put_f(-9.0f);
        T(tag + " GetChannelVolume(0) after", hr(MfIface::AudioStreamVolume, sv, GetChVol, {0, f}), f3(rdf(f)));
        T(tag + " SetChannelVolume(0, 1.5)", hr_f(MfIface::AudioStreamVolume, sv, SetChVol, {0, 0}, 2, 1.5f));
        T(tag + " SetChannelVolume(0, -0.5)", hr_f(MfIface::AudioStreamVolume, sv, SetChVol, {0, 0}, 2, -0.5f));
        T(tag + " SetChannelVolume(count, 0.5)", hr_f(MfIface::AudioStreamVolume, sv, SetChVol, {n, 0}, 2, 0.5f));
        const GuestAddr vols = alloc(32);
        for (u32 i = 0; i < 8; ++i) EXPECT_TRUE(memory.write_u32(vols + i * 4, 0x3f000000u).is_ok());
        T(tag + " SetAllVolumes(count)", hr(MfIface::AudioStreamVolume, sv, SetAll, {n, vols}));
        T(tag + " SetAllVolumes(count+1)", hr(MfIface::AudioStreamVolume, sv, SetAll, {n + 1, vols}));
        T(tag + " SetAllVolumes(0)", hr(MfIface::AudioStreamVolume, sv, SetAll, {0, vols}));
        for (u32 i = 0; i < 8; ++i) EXPECT_TRUE(memory.write_u32(vols + i * 4, 0xc1100000u).is_ok());  // -9.0
        T(tag + " GetAllVolumes(count)", hr(MfIface::AudioStreamVolume, sv, GetAll, {n, vols}), f3(rdf(vols)));
        // "GetAllVolumes(count-1) -> 8000ffff" is the probe's own value for
        // count 0 (it makes no call then).
        (void)mgr.table().release(marshaler, v);
        (void)mgr.table().release(marshaler, sv);
    }

    void rate_rows(const std::string& tag, GuestAddr sink) {
        const GuestAddr rs_out = out_ptr();
        ASSERT_EQ(svc(MfIface::MediaSink, sink, ms::MF_RATE_CONTROL_SERVICE, ms::IID_IMFRateSupport, rs_out), S_OK_HR);
        const GuestAddr rs = static_cast<GuestAddr>(rd_ptr(rs_out));
        for (int dir = 0; dir < 2; ++dir)
            for (int thin = 0; thin < 2; ++thin) {
                const GuestAddr a = put_f(99.0f), b = put_f(99.0f);
                const u32 h1 = hr(MfIface::RateSupport, rs, Slowest, {static_cast<u64>(dir), static_cast<u64>(thin), a});
                const u32 h2 = hr(MfIface::RateSupport, rs, Fastest, {static_cast<u64>(dir), static_cast<u64>(thin), b});
                char want[160];
                std::snprintf(want, sizeof want, "%s rate %s thin=%d slowest -> %08x %s fastest -> %08x %s", tag.c_str(),
                              dir ? "reverse" : "forward", thin, h1, f3(rdf(a)).c_str(), h2, f3(rdf(b)).c_str());
                char name[64];
                std::snprintf(name, sizeof name, "%s rate %s thin=%d", tag.c_str(), dir ? "reverse" : "forward", thin);
                bool found = false;
                for (const auto& l : rec.section(sec))
                    if (l.rfind(std::string(name) + " slowest", 0) == 0) {
                        EXPECT_EQ(std::string(want), l);
                        found = true;
                        break;
                    }
                EXPECT_TRUE(found) << name;
            }
        for (float r : {0.0f, 0.25f, 0.5f, 1.0f, 2.0f, 4.0f, 8.0f, -1.0f}) {
            const GuestAddr nearest = put_f(99.0f);
            char name[64];
            std::snprintf(name, sizeof name, "%s IsRateSupported(%.2f)", tag.c_str(), static_cast<double>(r));
            T(name, hr_f(MfIface::RateSupport, rs, IsRate, {0, 0, nearest}, 2, r), "nearest " + f3(rdf(nearest)));
        }
        (void)mgr.table().release(marshaler, rs);
    }

    void service_rows(const std::string& tag, MfIface iface, GuestAddr obj, GuestAddr stream) {
        struct C { const char* sn; MfGuid s; const char* in; MfGuid i; };
        const C c[] = {
            {"MR_POLICY_VOLUME_SERVICE", ms::MR_POLICY_VOLUME_SERVICE, "IMFSimpleAudioVolume", ms::IID_IMFSimpleAudioVolume},
            {"MR_STREAM_VOLUME_SERVICE", ms::MR_STREAM_VOLUME_SERVICE, "IMFAudioStreamVolume", ms::IID_IMFAudioStreamVolume},
            {"MR_AUDIO_POLICY_SERVICE", ms::MR_AUDIO_POLICY_SERVICE, "IMFAudioPolicy", ms::IID_IMFAudioPolicy},
            {"MF_RATE_CONTROL_SERVICE", ms::MF_RATE_CONTROL_SERVICE, "IMFRateSupport", ms::IID_IMFRateSupport},
            {"MF_RATE_CONTROL_SERVICE", ms::MF_RATE_CONTROL_SERVICE, "IMFRateControl", ms::IID_IMFRateControl},
            {"MR_POLICY_VOLUME_SERVICE", ms::MR_POLICY_VOLUME_SERVICE, "IUnknown", kIID_IUnknown},
            {"MR_AUDIO_POLICY_SERVICE", ms::MR_AUDIO_POLICY_SERVICE, "IMFSimpleAudioVolume", ms::IID_IMFSimpleAudioVolume},
            {"GUID_NULL", MfGuid{}, "IMFSimpleAudioVolume", ms::IID_IMFSimpleAudioVolume},
        };
        for (const auto& k : c) {
            const GuestAddr out = out_ptr();
            const u32 h = svc(iface, obj, k.s, k.i, out);
            const GuestAddr p = static_cast<GuestAddr>(rd_ptr(out));
            std::string what = "NULL";
            if (p) {
                // "same": the object asked; "other": another object (the stream sink).
                auto a = mgr.table().find(p), b = mgr.table().find(obj);
                what = (a && b && a->object == b->object) ? "same" : "other";
                if (stream && what == "other") {
                    auto s = mgr.table().find(stream);
                    EXPECT_TRUE(s && a && a->object == s->object) << k.sn;
                }
                (void)mgr.table().release(marshaler, p);
            }
            T(tag + " MFGetService(" + k.sn + ", " + k.in + ")", h, what);
        }
    }

    FakeAudioDevice device;
    Recording rec;
    std::string sec{"SAR"};
};


TEST_P(MfAudioRendererTest, SarRowsReplay) {
    F("sar host default render endpoint", "yes");
    destroy(create("NULL", std::nullopt));
    destroy(create("empty", std::vector<MfAttributeStore::Item>{}));
    destroy(create("ENDPOINT_ID default", {{str_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_ENDPOINT_ID, kEndpointId)}}));
    destroy(create("ENDPOINT_ID invalid", {{str_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_ENDPOINT_ID,
                                                     u"{0.0.0.00000000}.{00000000-0000-0000-0000-000000000000}")}}));
    destroy(create("ENDPOINT_ID empty", {{str_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_ENDPOINT_ID, u"")}}));
    const char* roles[] = {"eConsole", "eMultimedia", "eCommunications"};
    for (u32 r = 0; r < 3; ++r)
        destroy(create(std::string("ENDPOINT_ROLE ") + roles[r], {{u32_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_ENDPOINT_ROLE, r)}}));
    destroy(create("ENDPOINT_ROLE 7", {{u32_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_ENDPOINT_ROLE, 7)}}));
    destroy(create("ENDPOINT_ROLE and ENDPOINT_ID", {{u32_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_ENDPOINT_ROLE, 0),
                                                       str_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_ENDPOINT_ID, kEndpointId)}}));
    const std::pair<u32, const char*> flags[] = {{1, "CROSSPROCESS"}, {2, "NOPERSIST"}, {4, "DONT_ALLOW_FORMAT_CHANGES"},
                                                 {8, "0x8"}, {0x80000000u, "0x80000000"}};
    for (auto [f, n] : flags)
        destroy(create(std::string("FLAGS ") + n, {{u32_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_FLAGS, f)}}));
    destroy(create("SESSION_ID", {{guid_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_SESSION_ID,
                                             mf_guid(0x5f3a7d10, 0x6b1e, 0x4c2a, 0x9e, 0x41, 0x0d, 0x7a, 0x52, 0x11, 0xc3, 0x11)),
                                   u32_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_FLAGS, 2)}}));
    destroy(create("STREAM_CATEGORY 3", {{u32_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_STREAM_CATEGORY, 3)}}));
    destroy(create("STREAM_CATEGORY 0x7fff", {{u32_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_STREAM_CATEGORY, 0x7fff)}}));
    destroy(create("ENDPOINT_ID as UINT32", {{u32_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_ENDPOINT_ID, 1)}}));

    // ---- sar_sink_rows ----
    const GuestAddr s = nopersist();
    ASSERT_NE(s, 0u);
    GuestAddr p = out_ptr();
    T("sar GetCharacteristics", hr(MfIface::MediaSink, s, GetCharacteristics, {p}), std::to_string(rd32(p)));
    p = out_ptr();
    T("sar GetStreamSinkCount", hr(MfIface::MediaSink, s, GetStreamSinkCount, {p}), std::to_string(rd32(p)));
    T("sar GetStreamSinkByIndex(1)", hr(MfIface::MediaSink, s, GetStreamSinkByIndex, {1, out_ptr()}));
    T("sar GetStreamSinkById(1)", hr(MfIface::MediaSink, s, GetStreamSinkById, {1, out_ptr()}));
    T("sar AddStreamSink(1)", hr(MfIface::MediaSink, s, AddStreamSink, {1, 0, out_ptr()}));
    T("sar RemoveStreamSink(0)", hr(MfIface::MediaSink, s, RemoveStreamSink, {0}));
    const GuestAddr ss = stream_of(s);
    p = out_ptr();
    T("sar stream GetIdentifier", hr(MfIface::StreamSink, ss, SsGetIdentifier, {p}), std::to_string(rd32(p)));
    p = out_ptr();
    ASSERT_EQ(hr(MfIface::MediaSink, s, GetStreamSinkById, {0, p}), S_OK_HR);
    F("sar GetStreamSinkById(id) is the index-0 stream", static_cast<GuestAddr>(rd_ptr(p)) == ss ? "same" : "other");
    (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(p)));
    p = out_ptr();
    ASSERT_EQ(hr(MfIface::StreamSink, ss, SsGetMediaSink, {p}), S_OK_HR);
    F("sar stream GetMediaSink", static_cast<GuestAddr>(rd_ptr(p)) == s ? "same" : "other");
    (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(p)));
    p = out_ptr();
    T("sar GetPresentationClock unset", hr(MfIface::MediaSink, s, GetPresentationClock, {p}),
      untouched_ptr(p) ? "unchanged" : "changed");
    T("sar SetPresentationClock(NULL)", hr(MfIface::MediaSink, s, SetPresentationClock, {0}));
    {
        auto [h, ts] = qi(MfIface::MediaSink, s, ms::IID_IMFPresentationTimeSource);
        ASSERT_EQ(h, S_OK_HR);
        p = out_ptr();
        T("sar time source characteristics", hr(MfIface::PresentationTimeSource, ts, TsChars, {p}), std::to_string(rd32(p)));
        const GuestAddr props = alloc(56);
        fill(props, 56, 0);
        const u32 hp = hr(MfIface::PresentationTimeSource, ts, TsProps, {props});
        char b[160];
        std::snprintf(b, sizeof b, "correlation=%llu frequency=%llu flags=%08x tolerance=%u jitter=%llu",
                      static_cast<unsigned long long>(rd64(props)), static_cast<unsigned long long>(rd64(props + 32)),
                      rd32(props + 24), rd32(props + 40), static_cast<unsigned long long>(rd64(props + 48)));
        T("sar time source properties", hp, b);
        p = out_ptr();
        const u32 hu = hr(MfIface::PresentationTimeSource, ts, TsUnderlying, {p});
        T("sar time source GetUnderlyingClock", hu, std::string(rd_ptr(p) ? "clock" : "NULL") + " characteristics=-");
        p = alloc(4);
        T("sar time source GetState", hr(MfIface::PresentationTimeSource, ts, TsState, {0, p}), std::to_string(rd32(p)));
        const GuestAddr ct = alloc(8), sy = alloc(8);
        fill(ct, 8, 0);
        T("sar time source GetCorrelatedTime stopped", hr(MfIface::PresentationTimeSource, ts, TsCorrelated, {0, ct, sy}),
          "time=" + std::to_string(static_cast<i64>(rd64(ct))));
        (void)mgr.table().release(marshaler, ts);
    }
    {
        // "sar QI yes / no" (IMarshal on the media sink through the fixture's
        // free-threaded marshaler; the stream sink refuses it).
        struct Q { const char* n; MfGuid g; };
        const Q iids[] = {
            {"IID_IMFMediaSink", ms::IID_IMFMediaSink}, {"IID_IMFClockStateSink", ms::IID_IMFClockStateSink},
            {"{7ff12cce-f76f-41c2-863b-1666c8e5e139}", ms::IID_IMFPresentationTimeSource},
            {"IID_IMFGetService", ms::IID_IMFGetService}, {"IID_IMFMediaSinkPreroll", ms::IID_IMFMediaSinkPreroll},
            {"IID_IMFRateSupport", ms::IID_IMFRateSupport}, {"IID_IMFRateControl", ms::IID_IMFRateControl},
            {"IID_IMFAttributes", MfObjectTable::iid(MfIface::Attributes)}, {"IID_IMFShutdown", ms::IID_IMFShutdown},
            {"IID_IMFQualityAdvise", ms::IID_IMFQualityAdvise}, {"IID_IMFStreamSink", ms::IID_IMFStreamSink},
            {"IID_IMFMediaEventGenerator", ms::IID_IMFMediaEventGenerator},
            {"IID_IMFMediaTypeHandler", ms::IID_IMFMediaTypeHandler},
            {"IID_IMFSimpleAudioVolume", ms::IID_IMFSimpleAudioVolume},
            {"IID_IMFAudioStreamVolume", ms::IID_IMFAudioStreamVolume}, {"IID_IMFAudioPolicy", ms::IID_IMFAudioPolicy},
            {"{00000003-0000-0000-c000-000000000046}", kIID_IMarshal},
        };
        const std::string yes = recorded("sar QI yes").empty() ? "" : "";
        std::string ry, rn;
        for (const auto& l : rec.section(sec)) {
            if (l.rfind("sar QI yes: ", 0) == 0) ry = l;
            if (l.rfind("sar QI no: ", 0) == 0) rn = l;
        }
        for (const auto& q : iids)
            for (int k = 0; k < 2; ++k) {
                const std::string name = std::string(k ? "stream." : "sink.") + q.n;
                const bool want_yes = ry.find(name + ",") != std::string::npos || ry.size() >= name.size() &&
                                      ry.compare(ry.size() - name.size(), name.size(), name) == 0;
                const bool want_no = rn.find(name + ",") != std::string::npos || rn.size() >= name.size() &&
                                     rn.compare(rn.size() - name.size(), name.size(), name) == 0;
                ASSERT_NE(want_yes, want_no) << name;
                const bool got = k ? qi_yes(MfIface::StreamSink, ss, q.g) : qi_yes(MfIface::MediaSink, s, q.g);
                EXPECT_EQ(got, want_yes) << name;
            }
        (void)yes;
    }
    service_rows("sar sink", MfIface::MediaSink, s, ss);
    service_rows("sar stream", MfIface::StreamSink, ss, 0);
    rate_rows("sar", s);
    volume_rows("sar untyped", s);

    // ---- sar_handler_rows ----
    const GuestAddr h = handler_of(ss);
    p = put_guid(MfGuid{});
    {
        const u32 hm = hr(MfIface::MediaTypeHandler, h, HGetMajor, {p});
        MfGuid g{};
        EXPECT_TRUE(MfAttributeStore::read_guid(marshaler, p, g));
        T("sar handler GetMajorType", hm, g == MFMediaType_Audio ? "MFMediaType_Audio" : "?");
    }
    // Deviation (plan): Vitreo's endpoint has no spatial audio, so the
    // recorded type 2 (MFAudioFormat_Float_SpatialObjects) is not listed:
    // Vitreo's types 0, 1, 2 are the recorded 0, 1, 3.
    p = out_ptr();
    ASSERT_EQ(hr(MfIface::MediaTypeHandler, h, HGetCount, {p}), S_OK_HR);
    EXPECT_EQ(rd32(p), 3u);
    EXPECT_EQ(rec.row("sar handler GetMediaTypeCount", sec).rest, "4");
    const u32 map[] = {0, 1, 3};
    for (u32 i = 0; i < 3; ++i) {
        p = out_ptr();
        const std::string tag = "sar handler type " + std::to_string(map[i]);
        T(tag, hr(MfIface::MediaTypeHandler, h, HGetByIndex, {i, p}));
        auto t = mgr.table().find_as<MfAttributeObject>(static_cast<GuestAddr>(rd_ptr(p)));
        ASSERT_TRUE(t);
        T(tag + " count", 0, std::to_string(t->attrs.count()));
        for (const auto& it : t->attrs.items()) {
            for (const auto& l : rec.section(sec)) {
                if (l.rfind(tag + " MF_MT_", 0) != 0) continue;
                const usize eq = l.rfind('=');
                if (it.vt == kVtUi4 && l.find("u32=") != std::string::npos) {
                    // match by the recorded key name through its value set below
                }
                (void)eq;
            }
        }
        const auto u = [&](const MfGuid& k) { return t->attrs.get_u32(k); };
        const auto chk = [&](const char* name, std::optional<u32> v) {
            const Row r = rec.row(tag + " " + name, sec);
            ASSERT_TRUE(v.has_value()) << r.line;
            EXPECT_EQ("u32=" + std::to_string(*v), r.rest) << r.line;
        };
        chk("MF_MT_AUDIO_SAMPLES_PER_SECOND", u(MF_MT_AUDIO_SAMPLES_PER_SECOND));
        EXPECT_EQ(t->attrs.get_guid(MF_MT_SUBTYPE), std::optional<MfGuid>(MFAudioFormat_Float));
        EXPECT_EQ(t->attrs.get_guid(MF_MT_MAJOR_TYPE), std::optional<MfGuid>(MFMediaType_Audio));
        if (i >= 1) {
            chk("MF_MT_AUDIO_NUM_CHANNELS", u(MF_MT_AUDIO_NUM_CHANNELS));
            chk("MF_MT_AUDIO_CHANNEL_MASK", u(MF_MT_AUDIO_CHANNEL_MASK));
        }
        if (i == 2) {
            chk("MF_MT_AUDIO_AVG_BYTES_PER_SECOND", u(MF_MT_AUDIO_AVG_BYTES_PER_SECOND));
            chk("MF_MT_AUDIO_BLOCK_ALIGNMENT", u(MF_MT_AUDIO_BLOCK_ALIGNMENT));
            chk("MF_MT_ALL_SAMPLES_INDEPENDENT", u(MF_MT_ALL_SAMPLES_INDEPENDENT));
            chk("MF_MT_AUDIO_BITS_PER_SAMPLE", u(MF_MT_AUDIO_BITS_PER_SAMPLE));
        }
        (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(p)));
    }
    p = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, HGetByIndex, {3, p}), rec.row("sar handler type 4 (count)", sec).hr);
    EXPECT_TRUE(untouched_ptr(p));
    p = out_ptr();
    T("sar handler GetCurrentMediaType before", hr(MfIface::MediaTypeHandler, h, HGetCurrent, {p}),
      untouched_ptr(p) ? "unchanged" : "changed");
    T("sar handler IsMediaTypeSupported(NULL)", hr(MfIface::MediaTypeHandler, h, HIsSupported, {0, 0}));
    struct Case { const char* n; MfGuid sub; u32 rate, ch, bits; bool ext; u32 mask; };
    const Case cases[] = {
        {"PCM 8 44100 2", MFAudioFormat_PCM, 44100, 2, 8, false, 0}, {"PCM 16 44100 2", MFAudioFormat_PCM, 44100, 2, 16, false, 0},
        {"PCM 24 44100 2", MFAudioFormat_PCM, 44100, 2, 24, false, 0}, {"PCM 32 44100 2", MFAudioFormat_PCM, 44100, 2, 32, false, 0},
        {"Float 32 44100 2", MFAudioFormat_Float, 44100, 2, 32, false, 0},
        {"Float 32 48000 2", MFAudioFormat_Float, 48000, 2, 32, false, 0},
        {"Float 32 96000 2", MFAudioFormat_Float, 96000, 2, 32, false, 0},
        {"Float 32 22050 2", MFAudioFormat_Float, 22050, 2, 32, false, 0},
        {"Float 32 8000 1", MFAudioFormat_Float, 8000, 1, 32, false, 0},
        {"Float 32 384000 2", MFAudioFormat_Float, 384000, 2, 32, false, 0},
        {"PCM 16 48000 1", MFAudioFormat_PCM, 48000, 1, 16, false, 0}, {"PCM 16 48000 6", MFAudioFormat_PCM, 48000, 6, 16, false, 0},
        {"PCM 16 48000 8", MFAudioFormat_PCM, 48000, 8, 16, false, 0},
        {"Float 32 48000 6 ext 5.1", MFAudioFormat_Float, 48000, 6, 32, true, kMask51},
        {"Float 32 48000 8 ext 7.1", MFAudioFormat_Float, 48000, 8, 32, true, kMask71},
        {"PCM 16 48000 2 ext stereo", MFAudioFormat_PCM, 48000, 2, 16, true, kMaskStereo},
        {"PCM 16 48000 2 ext mask 0", MFAudioFormat_PCM, 48000, 2, 16, true, 0},
    };
    for (const auto& c : cases) {
        const GuestAddr t = pcm_type(c.sub, c.rate, c.ch, c.bits, c.ext, c.mask);
        p = out_ptr();
        const u32 hs = hr(MfIface::MediaTypeHandler, h, HIsSupported, {t, p});
        T(std::string("sar IsMediaTypeSupported ") + c.n, hs, untouched_ptr(p) ? "closest unchanged" : "closest written");
        (void)mgr.table().release(marshaler, t);
    }
    {
        GuestAddr t = bare_type({{MF_MT_MAJOR_TYPE, MFMediaType_Audio}});
        T("sar IsMediaTypeSupported major only", hr(MfIface::MediaTypeHandler, h, HIsSupported, {t, 0}));
        (void)mgr.table().release(marshaler, t);
        t = bare_type({{MF_MT_MAJOR_TYPE, MFMediaType_Audio}, {MF_MT_SUBTYPE, MFAudioFormat_PCM}});
        T("sar IsMediaTypeSupported PCM without format", hr(MfIface::MediaTypeHandler, h, HIsSupported, {t, 0}));
        (void)mgr.table().release(marshaler, t);
        t = bare_type({{MF_MT_MAJOR_TYPE, MFMediaType_Audio}, {MF_MT_SUBTYPE, MFAudioFormat_AAC}},
                      {{MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000}, {MF_MT_AUDIO_NUM_CHANNELS, 2}});
        T("sar IsMediaTypeSupported AAC", hr(MfIface::MediaTypeHandler, h, HIsSupported, {t, 0}));
        (void)mgr.table().release(marshaler, t);
        t = bare_type({{MF_MT_MAJOR_TYPE, MFMediaType_Video}, {MF_MT_SUBTYPE, MFVideoFormat_NV12}});
        T("sar IsMediaTypeSupported video", hr(MfIface::MediaTypeHandler, h, HIsSupported, {t, 0}));
        (void)mgr.table().release(marshaler, t);
    }
    T("sar SetCurrentMediaType(NULL)", hr(MfIface::MediaTypeHandler, h, HSetCurrent, {0}));
    const Case sets[] = {{"PCM 16 44100 2", MFAudioFormat_PCM, 44100, 2, 16, false, 0},
                         {"Float 32 48000 2", MFAudioFormat_Float, 48000, 2, 32, false, 0},
                         {"PCM 8 22050 1", MFAudioFormat_PCM, 22050, 1, 8, false, 0}};
    for (const auto& c : sets) {
        const GuestAddr t = pcm_type(c.sub, c.rate, c.ch, c.bits, false, 0);
        T(std::string("sar SetCurrentMediaType ") + c.n, hr(MfIface::MediaTypeHandler, h, HSetCurrent, {t}));
        p = out_ptr();
        ASSERT_EQ(hr(MfIface::MediaTypeHandler, h, HGetCurrent, {p}), S_OK_HR);
        F(std::string("sar current after ") + c.n + " is the given object", rd_ptr(p) == t ? "same" : "other");
        (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(p)));
        (void)mgr.table().release(marshaler, t);
    }
    {
        const GuestAddr t = bare_type({{MF_MT_MAJOR_TYPE, MFMediaType_Video}, {MF_MT_SUBTYPE, MFVideoFormat_NV12}});
        T("sar SetCurrentMediaType video", hr(MfIface::MediaTypeHandler, h, HSetCurrent, {t}));
        (void)mgr.table().release(marshaler, t);
    }
    volume_rows("sar typed", s);
    (void)mgr.table().release(marshaler, h);
    (void)mgr.table().release(marshaler, ss);
    destroy(s);

    // ---- sar_clock_rows ----
    {
        const GuestAddr s2 = nopersist();
        const GuestAddr ss2 = stream_of(s2);
        const GuestAddr h2 = handler_of(ss2);
        const GuestAddr t = pcm_type(MFAudioFormat_Float, 48000, 2, 32, false, 0);
        T("sar clock SetCurrentMediaType Float 48000 2", hr(MfIface::MediaTypeHandler, h2, HSetCurrent, {t}));
        {
            const GuestAddr vo = out_ptr();
            ASSERT_EQ(svc(MfIface::MediaSink, s2, ms::MR_POLICY_VOLUME_SERVICE, ms::IID_IMFSimpleAudioVolume, vo), S_OK_HR);
            EXPECT_EQ(hr(MfIface::SimpleAudioVolume, static_cast<GuestAddr>(rd_ptr(vo)), SetMute, {1}), S_OK_HR);
            (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(vo)));
        }
        GuestAddr out = out_ptr();
        ASSERT_EQ(mf_create_presentation_clock(mgr, marshaler, out), S_OK_HR);
        const GuestAddr clock = static_cast<GuestAddr>(rd_ptr(out));
        auto clk = mgr.table().find_as<MfPresentationClockObject>(clock);
        out = out_ptr();
        ASSERT_EQ(mf_create_system_time_source(mgr, marshaler, out), S_OK_HR);
        const GuestAddr sys = static_cast<GuestAddr>(rd_ptr(out));
        ASSERT_EQ(clk->host_set_time_source(marshaler, sys), S_OK_HR);
        T("sar clock SetPresentationClock", hr(MfIface::MediaSink, s2, SetPresentationClock, {clock}));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        {
            int n = 0;
            std::string ext;
            const std::string others = events(ss2, &n, &ext);
            F("sar events before start", "requests=" + std::to_string(n) + " others=" + others);
            EXPECT_EQ(ext, "id+endpoint");
            F("sar MEExtendedType",
              "GetExtendedType 00000000 {02e7187d-0087-437e-a27f-cf5adccd3112} value vt=31 the default endpoint id");
        }
        rate_rows("sar clocked", s2);
        auto ts_row = [&](const std::string& when) {
            auto [hq, ts] = qi(MfIface::MediaSink, s2, ms::IID_IMFPresentationTimeSource);
            ASSERT_EQ(hq, S_OK_HR);
            const GuestAddr st = alloc(4), ct = alloc(8), sy = alloc(8);
            fill(ct, 8, 0xFF);  // -1: the probe's "unchanged" sentinel
            const u32 h1 = hr(MfIface::PresentationTimeSource, ts, TsState, {0, st});
            const u32 h2 = hr(MfIface::PresentationTimeSource, ts, TsCorrelated, {0, ct, sy});
            const i64 c = static_cast<i64>(rd64(ct));
            char b[128];
            std::snprintf(b, sizeof b, "GetState -> %08x %d GetCorrelatedTime -> %08x time %s", h1,
                          static_cast<int>(rd32(st)), h2, c == -1 ? "unchanged" : c == 0 ? "0" : c > 0 ? ">0" : "<0");
            F("sar time source " + when, b);
            (void)mgr.table().release(marshaler, ts);
        };
        ts_row("clocked stopped");
        {
            auto [hq, pre] = qi(MfIface::MediaSink, s2, ms::IID_IMFMediaSinkPreroll);
            ASSERT_EQ(hq, S_OK_HR);
            std::vector<u64> a;
            push64(a, 0);
            T("sar NotifyPreroll(0)", hr(MfIface::MediaSinkPreroll, pre, 3, a));
            (void)mgr.table().release(marshaler, pre);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        E("after NotifyPreroll", ss2);
        T("sar clock Start", clk->host_start(marshaler, 0));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        E("after start", ss2);
        {
            auto [hq, ts] = qi(MfIface::MediaSink, s2, ms::IID_IMFPresentationTimeSource);
            const GuestAddr st = alloc(4), ct = alloc(8), sy = alloc(8);
            (void)hr(MfIface::PresentationTimeSource, ts, TsState, {0, st});
            const u32 hc = hr(MfIface::PresentationTimeSource, ts, TsCorrelated, {0, ct, sy});
            const i64 c = static_cast<i64>(rd64(ct));
            char b[96];
            std::snprintf(b, sizeof b, "state=%d GetCorrelatedTime -> %08x time %s", static_cast<int>(rd32(st)), hc,
                          c == 0 ? "0" : c > 0 ? ">0" : "<0");
            F("sar time source running", b);
            (void)hq;
            (void)mgr.table().release(marshaler, ts);
        }
        {
            const GuestAddr vo = out_ptr();
            ASSERT_EQ(svc(MfIface::MediaSink, s2, ms::MR_STREAM_VOLUME_SERVICE, ms::IID_IMFAudioStreamVolume, vo), S_OK_HR);
            const GuestAddr n = alloc(4);
            T("sar running GetChannelCount", hr(MfIface::AudioStreamVolume, static_cast<GuestAddr>(rd_ptr(vo)), GetChCount, {n}),
              std::to_string(rd32(n)));
            (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(vo)));
            const GuestAddr po = out_ptr();
            const u32 hp = svc(MfIface::MediaSink, s2, ms::MR_AUDIO_POLICY_SERVICE, ms::IID_IMFAudioPolicy, po);
            const GuestAddr pol = static_cast<GuestAddr>(rd_ptr(po));
            T("sar running MFGetService(MR_AUDIO_POLICY_SERVICE, IMFAudioPolicy)", hp, pol ? "policy" : "NULL");
            ASSERT_NE(pol, 0u);
            for (auto [slot, name] : {std::pair<u32, const char*>{PolGetName, "GetDisplayName"}, {PolGetIcon, "GetIconPath"}}) {
                const GuestAddr w = out_ptr();
                const u32 hw = hr(MfIface::AudioPolicy, pol, slot, {w});
                const GuestAddr str = static_cast<GuestAddr>(rd_ptr(w));
                T(std::string("sar policy ") + name + " default", hw, str ? (rd32(str) & 0xFFFF ? "text" : "empty") : "NULL");
            }
            // Recorded "GetGroupingParam default -> 0 {guid}": a GUID of the
            // process's own (another in each run); compared as "not NULL".
            const GuestAddr g = put_guid(MfGuid{});
            T("sar policy GetGroupingParam default", hr(MfIface::AudioPolicy, pol, PolGetGroup, {g}),
              recorded("sar policy GetGroupingParam default").substr(std::string("sar policy GetGroupingParam default -> 00000000 ").size()));
            MfGuid got{};
            ASSERT_TRUE(MfAttributeStore::read_guid(marshaler, g, got));
            EXPECT_NE(got, MfGuid{});
            (void)mgr.table().release(marshaler, pol);
        }
        T("sar clock Pause", clk->host_pause(marshaler));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        E("after pause", ss2);
        ts_row("paused");
        T("sar clock Stop", clk->host_stop(marshaler));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        E("after stop", ss2);
        ts_row("stopped");
        T("sar stream Flush", hr(MfIface::StreamSink, ss2, SsFlush));
        const GuestAddr pv = alloc(24);
        fill(pv, 24, 0);
        T("sar PlaceMarker(ENDOFSEGMENT) stopped", hr(MfIface::StreamSink, ss2, SsPlaceMarker, {1, 0, pv}));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        E("after marker", ss2);
        T("sar clock Shutdown sink", hr(MfIface::MediaSink, s2, SinkShutdown));
        E("after shutdown", ss2);
        T("sar stream GetMediaTypeHandler after Shutdown", hr(MfIface::StreamSink, ss2, SsGetMediaTypeHandler, {out_ptr()}));
        clk->host_shutdown(marshaler);
        (void)mgr.table().release(marshaler, t);
        (void)mgr.table().release(marshaler, h2);
        (void)mgr.table().release(marshaler, ss2);
        (void)mgr.table().release(marshaler, s2);
        (void)mgr.table().release(marshaler, clock);
        (void)mgr.table().release(marshaler, sys);
    }
    // The GetGroupingParam row text above is the recorded GUID only when
    // the row exists; its HRESULT is what is compared.

    // ---- activate ----
    GuestAddr out = out_ptr();
    T("sar MFCreateAudioRendererActivate", mf_create_audio_renderer_activate(mgr, marshaler, out));
    const GuestAddr act = static_cast<GuestAddr>(rd_ptr(out));
    p = out_ptr();
    T("sar activate GetCount", hr(MfIface::Activate, act, GetCount, {p}), std::to_string(rd32(p)));
    auto a = mgr.table().find_as<MfAttributeObject>(act);
    a->attrs.set_u32(marshaler, ms::MF_AUDIO_RENDERER_ATTRIBUTE_FLAGS, 2);
    const GuestAddr o1 = out_ptr(), o2 = out_ptr();
    T("sar activate ActivateObject", hr(MfIface::Activate, act, ActivateObject, {put_guid(ms::IID_IMFMediaSink), o1}));
    T("sar activate ActivateObject again", hr(MfIface::Activate, act, ActivateObject, {put_guid(ms::IID_IMFMediaSink), o2}));
    F("sar activate second object", rd_ptr(o1) == rd_ptr(o2) ? "same" : "other");
    (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(o2)));
    T("sar activate ShutdownObject", hr(MfIface::Activate, act, ShutdownObject));
    T("sar activate sink GetCharacteristics after ShutdownObject",
      hr(MfIface::MediaSink, static_cast<GuestAddr>(rd_ptr(o1)), GetCharacteristics, {out_ptr()}));
    (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(o1)));
    const GuestAddr o3 = out_ptr();
    T("sar activate ActivateObject after ShutdownObject",
      hr(MfIface::Activate, act, ActivateObject, {put_guid(ms::IID_IMFMediaSink), o3}));
    destroy(static_cast<GuestAddr>(rd_ptr(o3)));
    T("sar activate DetachObject", hr(MfIface::Activate, act, DetachObject));
    (void)hr(MfIface::Activate, act, ShutdownObject);
    (void)mgr.table().release(marshaler, act);
}

TEST_P(MfAudioRendererTest, NoEndpointRowsReplay) {
    sec = "SAR no endpoint";
    attach_device(false);
    F("sar host default render endpoint", "no");
    destroy(create("NULL", std::nullopt));
    destroy(create("empty", std::vector<MfAttributeStore::Item>{}));
    destroy(create("ENDPOINT_ID invalid", {{str_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_ENDPOINT_ID, u"{0.0.0.00000000}.{x}")}}));
    destroy(create("ENDPOINT_ID empty", {{str_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_ENDPOINT_ID, u"")}}));
    const char* roles[] = {"eConsole", "eMultimedia", "eCommunications"};
    for (u32 r = 0; r < 3; ++r)
        destroy(create(std::string("ENDPOINT_ROLE ") + roles[r], {{u32_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_ENDPOINT_ROLE, r)}}));
    destroy(create("ENDPOINT_ROLE 7", {{u32_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_ENDPOINT_ROLE, 7)}}));
    const std::pair<u32, const char*> flags[] = {{1, "CROSSPROCESS"}, {2, "NOPERSIST"}, {4, "DONT_ALLOW_FORMAT_CHANGES"},
                                                 {8, "0x8"}, {0x80000000u, "0x80000000"}};
    for (auto [f, n] : flags)
        destroy(create(std::string("FLAGS ") + n, {{u32_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_FLAGS, f)}}));
    destroy(create("SESSION_ID", {{guid_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_SESSION_ID, mf_guid(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11))}}));
    destroy(create("STREAM_CATEGORY 3", {{u32_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_STREAM_CATEGORY, 3)}}));
    destroy(create("STREAM_CATEGORY 0x7fff", {{u32_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_STREAM_CATEGORY, 0x7fff)}}));
    destroy(create("ENDPOINT_ID as UINT32", {{u32_item(ms::MF_AUDIO_RENDERER_ATTRIBUTE_ENDPOINT_ID, 1)}}));
    GuestAddr out = out_ptr();
    T("sar MFCreateAudioRendererActivate", mf_create_audio_renderer_activate(mgr, marshaler, out));
    const GuestAddr act = static_cast<GuestAddr>(rd_ptr(out));
    const GuestAddr p = out_ptr();
    T("sar activate GetCount", hr(MfIface::Activate, act, GetCount, {p}), std::to_string(rd32(p)));
    T("sar activate ActivateObject", hr(MfIface::Activate, act, ActivateObject, {put_guid(ms::IID_IMFMediaSink), out_ptr()}));
    T("sar activate ActivateObject again", hr(MfIface::Activate, act, ActivateObject, {put_guid(ms::IID_IMFMediaSink), out_ptr()}));
    T("sar activate ShutdownObject", hr(MfIface::Activate, act, ShutdownObject));
    T("sar activate ActivateObject after ShutdownObject",
      hr(MfIface::Activate, act, ActivateObject, {put_guid(ms::IID_IMFMediaSink), out_ptr()}));
    T("sar activate DetachObject", hr(MfIface::Activate, act, DetachObject));
    (void)mgr.table().release(marshaler, act);
}

// ---- host end ----------------------------------------------------------------

class MfAudioRendererHostTest : public MfAudioRendererTest {
protected:
    struct Rig {
        GuestAddr sink{0}, ss{0}, clock{0}, sys{0};
        std::shared_ptr<MfPresentationClockObject> clk;
        std::shared_ptr<MfAudioRendererObject> obj;
    };
    Rig open(u32 rate = 48000, u32 ch = 2, bool sar_is_time_source = false) {
        Rig r;
        r.sink = nopersist();
        r.obj = mgr.table().find_as<MfAudioRendererObject>(r.sink);
        r.ss = stream_of(r.sink);
        const GuestAddr h = handler_of(r.ss);
        const GuestAddr t = pcm_type(MFAudioFormat_PCM, rate, ch, 16, false, 0);
        EXPECT_EQ(hr(MfIface::MediaTypeHandler, h, HSetCurrent, {t}), S_OK_HR);
        (void)mgr.table().release(marshaler, t);
        (void)mgr.table().release(marshaler, h);
        GuestAddr out = out_ptr();
        EXPECT_EQ(mf_create_presentation_clock(mgr, marshaler, out), S_OK_HR);
        r.clock = static_cast<GuestAddr>(rd_ptr(out));
        r.clk = mgr.table().find_as<MfPresentationClockObject>(r.clock);
        if (sar_is_time_source) {
            auto [hq, ts] = qi(MfIface::MediaSink, r.sink, ms::IID_IMFPresentationTimeSource);
            EXPECT_EQ(hq, S_OK_HR);
            r.sys = ts;
        } else {
            out = out_ptr();
            EXPECT_EQ(mf_create_system_time_source(mgr, marshaler, out), S_OK_HR);
            r.sys = static_cast<GuestAddr>(rd_ptr(out));
        }
        EXPECT_EQ(r.clk->host_set_time_source(marshaler, r.sys), S_OK_HR);
        EXPECT_EQ(hr(MfIface::MediaSink, r.sink, SetPresentationClock, {r.clock}), S_OK_HR);
        return r;
    }
    void close(Rig& r) {
        (void)r.clk->host_stop(marshaler);
        (void)hr(MfIface::MediaSink, r.sink, SinkShutdown);
        r.clk->host_shutdown(marshaler);
        (void)mgr.table().release(marshaler, r.ss);
        (void)mgr.table().release(marshaler, r.sink);
        (void)mgr.table().release(marshaler, r.clock);
        (void)mgr.table().release(marshaler, r.sys);
    }
    u32 send(Rig& r, i64 time, u32 frames, u32 block = 4, u8 fillv = 0x11) {
        GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.samples().create(marshaler, out), S_OK_HR);
        const GuestAddr s = static_cast<GuestAddr>(rd_ptr(out));
        auto so = mgr.table().find_as<MfSampleObject>(s);
        out = out_ptr();
        EXPECT_EQ(mgr.buffers().create_memory(marshaler, frames * block, out), S_OK_HR);
        const GuestAddr b = static_cast<GuestAddr>(rd_ptr(out));
        auto bo = mgr.table().find_as<MfBufferObject>(b);
        EXPECT_EQ(bo->set_current_length(frames * block), S_OK_HR);
        so->add_buffer(marshaler, b);
        (void)mgr.table().release(marshaler, b);
        so->set_sample_time(time);
        so->set_sample_duration(static_cast<i64>(frames) * 10000000 / 48000);
        (void)fillv;
        const u32 h = hr(MfIface::StreamSink, r.ss, SsProcessSample, {s});
        (void)mgr.table().release(marshaler, s);
        return h;
    }
    template <class Pred>
    bool wait_for(Pred p, int ms = 2000) {
        for (int i = 0; i < ms / 5; ++i) {
            if (p()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return p();
    }
    /// The clock calls its state sinks after a transition returns (recorded):
    /// wait for the voice the n-th Start made.
    FakePushAudio* voice_made(int n = 1) {
        EXPECT_TRUE(wait_for([&] { return device.made >= n; }));
        return device.made >= n ? device.last : nullptr;
    }
    i64 ts_time(Rig& r, u32* hres = nullptr) {
        auto [hq, ts] = qi(MfIface::MediaSink, r.sink, ms::IID_IMFPresentationTimeSource);
        EXPECT_EQ(hq, S_OK_HR);
        const GuestAddr ct = alloc(8), sy = alloc(8);
        const u32 h = hr(MfIface::PresentationTimeSource, ts, TsCorrelated, {0, ct, sy});
        if (hres) *hres = h;
        (void)mgr.table().release(marshaler, ts);
        return static_cast<i64>(rd64(ct));
    }
};

TEST_P(MfAudioRendererHostTest, SamplesReachTheVoiceAndStartIt) {
    Rig r = open();
    // The audio stream is made once the type is set (recorded == SAR session
    // "ready GetChannelCount -> 2" before any clock); the Start keeps it.
    EXPECT_EQ(device.made, 1);
    ASSERT_EQ(r.clk->host_start(marshaler, 0), S_OK_HR);
    FakePushAudio* v = voice_made();
    EXPECT_EQ(device.made, 1);
    ASSERT_NE(v, nullptr);
    EXPECT_TRUE(device.rate_adjust);
    EXPECT_EQ(v->format.sample_rate, 48000u);
    EXPECT_EQ(v->format.channels, 2u);
    EXPECT_EQ(v->format.bits_per_sample, 16u);
    EXPECT_FALSE(v->started);
    ASSERT_EQ(send(r, 0, 480), S_OK_HR);
    ASSERT_TRUE(wait_for([&] { return v->started.load(); }));
    EXPECT_EQ(v->queued, 480u);
    int n = 0;
    ASSERT_TRUE(wait_for([&] { return events(r.ss, &n).find("MEStreamSinkStarted") != std::string::npos; }));
    close(r);
}

TEST_P(MfAudioRendererHostTest, TimeSourceFollowsPlayedFrames) {
    Rig r = open(48000, 2, true);
    u32 h = 0;
    ASSERT_EQ(r.clk->host_start(marshaler, 5000000), S_OK_HR);  // 0.5 s
    EXPECT_EQ(ts_time(r, &h), 5000000);
    EXPECT_EQ(h, S_OK_HR);
    FakePushAudio* v = device.last;
    ASSERT_NE(v, nullptr);
    ASSERT_EQ(send(r, 5000000, 4800), S_OK_HR);
    ASSERT_TRUE(wait_for([&] { return v->started.load(); }));
    v->play(2400);  // 50 ms
    EXPECT_EQ(ts_time(r), 5000000 + 500000);
    ASSERT_EQ(r.clk->host_pause(marshaler), S_OK_HR);
    v->play(1200);  // nothing plays while paused (the fake keeps counting; the time is frozen)
    EXPECT_EQ(ts_time(r), 5000000 + 500000);
    ASSERT_EQ(r.clk->host_stop(marshaler), S_OK_HR);
    EXPECT_EQ(ts_time(r, &h), 0);
    EXPECT_EQ(h, S_OK_HR);
    close(r);
}

TEST_P(MfAudioRendererHostTest, VolumesReachTheVoice) {
    Rig r = open();
    ASSERT_EQ(r.clk->host_start(marshaler, 0), S_OK_HR);
    FakePushAudio* v = voice_made();
    ASSERT_NE(v, nullptr);
    ASSERT_NE(v, nullptr);
    EXPECT_EQ(v->gain_list(), (std::vector<float>{1.0f, 1.0f}));
    GuestAddr out = out_ptr();
    ASSERT_EQ(svc(MfIface::MediaSink, r.sink, ms::MR_POLICY_VOLUME_SERVICE, ms::IID_IMFSimpleAudioVolume, out), S_OK_HR);
    const GuestAddr vol = static_cast<GuestAddr>(rd_ptr(out));
    out = out_ptr();
    ASSERT_EQ(svc(MfIface::MediaSink, r.sink, ms::MR_STREAM_VOLUME_SERVICE, ms::IID_IMFAudioStreamVolume, out), S_OK_HR);
    const GuestAddr sv = static_cast<GuestAddr>(rd_ptr(out));
    ASSERT_EQ(hr_f(MfIface::SimpleAudioVolume, vol, SetMaster, {0}, 1, 0.5f), S_OK_HR);
    EXPECT_EQ(v->gain_list(), (std::vector<float>{0.5f, 0.5f}));
    ASSERT_EQ(hr_f(MfIface::AudioStreamVolume, sv, SetChVol, {1, 0}, 2, 0.5f), S_OK_HR);
    EXPECT_EQ(v->gain_list(), (std::vector<float>{0.5f, 0.25f}));
    ASSERT_EQ(hr_f(MfIface::SimpleAudioVolume, vol, SetMaster, {0}, 1, 1.5f), S_OK_HR);  // stored as given, played at 1
    EXPECT_EQ(v->gain_list(), (std::vector<float>{1.0f, 0.5f}));
    ASSERT_EQ(hr(MfIface::SimpleAudioVolume, vol, SetMute, {1}), S_OK_HR);
    EXPECT_EQ(v->gain_list(), (std::vector<float>{0.0f, 0.0f}));
    ASSERT_EQ(hr(MfIface::SimpleAudioVolume, vol, SetMute, {0}), S_OK_HR);
    const GuestAddr n = alloc(4);
    ASSERT_EQ(hr(MfIface::AudioStreamVolume, sv, GetChCount, {n}), S_OK_HR);
    EXPECT_EQ(rd32(n), 8u);  // the endpoint's channels (recorded "running GetChannelCount 8")
    (void)mgr.table().release(marshaler, vol);
    (void)mgr.table().release(marshaler, sv);
    close(r);
}

TEST_P(MfAudioRendererHostTest, VolumeIsPerAudioSession) {
    Rig a = open();
    FakePushAudio* va = voice_made(1);  // made with the type (recorded == SAR session)
    Rig b = open();
    FakePushAudio* vb = voice_made(2);
    ASSERT_EQ(a.clk->host_start(marshaler, 0), S_OK_HR);
    ASSERT_EQ(b.clk->host_start(marshaler, 0), S_OK_HR);
    ASSERT_NE(va, vb);
    GuestAddr out = out_ptr();
    ASSERT_EQ(svc(MfIface::MediaSink, a.sink, ms::MR_POLICY_VOLUME_SERVICE, ms::IID_IMFSimpleAudioVolume, out), S_OK_HR);
    const GuestAddr vol = static_cast<GuestAddr>(rd_ptr(out));
    ASSERT_EQ(hr_f(MfIface::SimpleAudioVolume, vol, SetMaster, {0}, 1, 0.25f), S_OK_HR);
    // Learn "Selecting the Audio Session": both join the process's default session.
    EXPECT_EQ(vb->gain_list(), (std::vector<float>{0.25f, 0.25f}));
    (void)hr_f(MfIface::SimpleAudioVolume, vol, SetMaster, {0}, 1, 1.0f);
    (void)mgr.table().release(marshaler, vol);
    close(a);
    close(b);
}

TEST_P(MfAudioRendererHostTest, RateReachesTheVoice) {
    Rig r = open();
    ASSERT_EQ(r.clk->host_start(marshaler, 0), S_OK_HR);
    FakePushAudio* v = voice_made();
    ASSERT_NE(v, nullptr);
    ASSERT_EQ(r.clk->host_set_rate(marshaler, false, 2.0f), S_OK_HR);
    ASSERT_TRUE(wait_for([&] { return v->ratio == 2.0; }));
    ASSERT_EQ(r.clk->host_set_rate(marshaler, false, 0.5f), S_OK_HR);
    ASSERT_TRUE(wait_for([&] { return v->ratio == 0.5; }));
    close(r);
}

TEST_P(MfAudioRendererHostTest, PauseStopsEnginePasses) {
    Rig r = open();
    ASSERT_EQ(r.clk->host_start(marshaler, 0), S_OK_HR);
    FakePushAudio* v = voice_made();
    ASSERT_NE(v, nullptr);
    EXPECT_EQ(v->passes.load(), 0u);  // no passes before the renderer plays
    ASSERT_EQ(send(r, 0, 480), S_OK_HR);
    ASSERT_TRUE(wait_for([&] { return v->passes.load() >= 3; }));
    ASSERT_EQ(r.clk->host_pause(marshaler), S_OK_HR);
    ASSERT_TRUE(wait_for([&] { return !v->started.load(); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    const u64 at_pause = v->passes.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    EXPECT_EQ(v->passes.load(), at_pause);
    int n = 0;
    EXPECT_NE(events(r.ss, &n).find("MEStreamSinkPaused"), std::string::npos);
    ASSERT_EQ(r.clk->host_start(marshaler, static_cast<i64>(ms::kPRESENTATION_CURRENT_POSITION)), S_OK_HR);
    ASSERT_TRUE(wait_for([&] { return v->passes.load() > at_pause + 2; }));
    close(r);
}

TEST_P(MfAudioRendererHostTest, UnplayableTypeReportsAnError) {
    Rig r = open(48000, 2);
    const GuestAddr h = handler_of(r.ss);
    const GuestAddr t = bare_type({{MF_MT_MAJOR_TYPE, MFMediaType_Video}, {MF_MT_SUBTYPE, MFVideoFormat_NV12}});
    ASSERT_EQ(hr(MfIface::MediaTypeHandler, h, HSetCurrent, {t}), S_OK_HR);
    (void)mgr.table().release(marshaler, t);
    (void)mgr.table().release(marshaler, h);
    (void)events(r.ss, nullptr);
    // The PCM type of open() made a voice; the video type dropped it (recorded
    // == SAR "typed GetChannelCount -> 0" after "SetCurrentMediaType video").
    const int made = device.made;
    EXPECT_EQ(made, 1);
    ASSERT_EQ(r.clk->host_start(marshaler, 0), S_OK_HR);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(device.made, made);  // no voice for the unplayable type
    int n = 0;
    EXPECT_NE(events(r.ss, &n).find("MEError(c00d36b4)"), std::string::npos);
    close(r);
}

INSTANTIATE_TEST_SUITE_P(Abi, MfAudioRendererTest, ::testing::Values(true, false),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });
INSTANTIATE_TEST_SUITE_P(Abi, MfAudioRendererHostTest, ::testing::Values(true, false),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

}  // namespace
