// Shared pieces of the renderer session replays (== SAR session, == EVR
// session; tools/oracle_probe/mf_m6_renderer_sections.c): the probe's
// rp_partial over renderer activates, rp_full_topology (the loader section's
// resolved_rows plus the renderer's input type), rp_rate_rows, rp_set_rate,
// and an audio device that plays what it is given while it runs.
#pragma once

#include "mf_session_test_fixture.hpp"

#include "winapi/media/evr/evr_media_sink.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"
#include "winapi/media/mft/mft_type_negotiation.hpp"

namespace vitreo::winapi::mfsessiontest {

/// A push voice whose engine plays every queued frame each engine pass
/// while started (the SAR's clock then runs as fast as samples arrive).
class PlayingPushAudio final : public audio::IAudioPushVoice {
public:
    explicit PlayingPushAudio(const audio::PcmFormat& f) : format(f) {}
    bool start() override { started = true; return true; }
    void pause() override { started = false; }
    void reset() override {
        std::lock_guard<std::mutex> lock(mu);
        queued = played = 0;
    }
    u32 padding_frames() const override {
        std::lock_guard<std::mutex> lock(mu);
        return static_cast<u32>(queued - played);
    }
    bool submit(const u8*, u32 count, bool) override {
        std::lock_guard<std::mutex> lock(mu);
        queued += count;
        return true;
    }
    void engine_pass(u64) override {
        if (!started) return;
        std::lock_guard<std::mutex> lock(mu);
        // Everything queued plays at once (the test's clock runs as fast
        // as the SAR is fed).
        played = queued;
    }
    u64 played_frames() const override {
        std::lock_guard<std::mutex> lock(mu);
        return played;
    }
    u32 latency_frames() const override { return 0; }
    void set_channel_gains(const float*, u32) override {}
    bool set_rate_ratio(double r) override { return r >= 0.125 && r <= 8.0; }
    audio::PcmFormat format;
    mutable std::mutex mu;
    u64 queued{0}, played{0};
    std::atomic<bool> started{false};
};

class PlayingAudioDevice final : public audio::IAudioRenderer {
public:
    std::unique_ptr<audio::IAudioVoice> create_voice(const audio::PcmFormat&, const u8*, u32) override { return {}; }
    std::unique_ptr<audio::IAudioPushVoice> create_push_voice(const audio::PcmFormat& f, u32, bool) override {
        ++made;
        return std::make_unique<PlayingPushAudio>(f);
    }
    std::atomic<int> made{0};
};

class MfRendererSessionTest : public MfSessionTest {
protected:
    // IMFRateSupport 3-5, IMFRateControl SetRate 3.
    enum : u32 { RsSlowest = 3, RsFastest = 4, RsIsRate = 5, RcSetRate = 3 };
    enum : u32 { SsGetService = 3 };

    /// An endpoint of @p rate Hz, @p ch channels (float mix) and the device.
    void attach_audio(u32 rate, u16 ch, u32 mask) {
        auto& sv = mgr.services();
        sv.audio_endpoint = [rate, ch, mask](MfPlatServices::AudioEndpoint& ep) {
            ep.id = u"Vitreo.Test.Render";
            ep.mix.sample_rate = rate;
            ep.mix.channels = ch;
            ep.mix.bits_per_sample = 32;
            ep.mix.float_samples = true;
            ep.mix.channel_mask = mask;
            return true;
        };
        sv.audio_renderer = [this] { return &audio_device; };
    }
    void detach_audio() {
        mgr.services().audio_renderer = nullptr;
        mgr.services().audio_endpoint = nullptr;
    }
    PlayingAudioDevice audio_device;

    /// The probe's video window (winoracle-gpu's 1978x1018 desktop): an
    /// overlapped 336x288 window, a 320x249 client area (recorded
    /// == EVR session "ready GetVideoPosition ... dst 0,0,320,249").
    static constexpr u64 kVideoWindow = 0x10010;
    void attach_video() {
        auto& sv = mgr.services();
        sv.display_size = [](i32& w, i32& h) {
            w = 1978;
            h = 1018;
            return true;
        };
        sv.client_size = [this](u64 hwnd, i32& w, i32& h) {
            std::lock_guard<std::mutex> lock(video_mu);
            if (hwnd != kVideoWindow) return false;
            w = client_w;
            h = client_h;
            return true;
        };
        sv.present_video = [this](u64, const u8*, i32, i32, i32, i32, i32, i32) { ++frames_presented; };
        sv.hide_video = [](u64) {};
        sv.display_refresh_hz = [this] { return refresh_hz.load(); };
    }
    /// The display's refresh rate: winoracle-gpu's Remote Display Adapter
    /// (32 Hz, the RDP desktop the pass-1 to pass-22 renderer recordings ran
    /// in: == EVR session "GetFastestRate(forward) -> 1.000" = MulDiv(32, 1,
    /// 30) for v.mp4's 30 fps); == EVR quality values decoder session ran on
    /// its 240 Hz console ("monitor Hz: 240").
    std::atomic<u32> refresh_hz{32};
    void resize_video_window(i32 w, i32 h) {
        std::lock_guard<std::mutex> lock(video_mu);
        client_w = w;
        client_h = h;
    }
    void detach_video() {
        auto& sv = mgr.services();
        sv.display_size = nullptr;
        sv.client_size = nullptr;
        sv.present_video = nullptr;
        sv.hide_video = nullptr;
        sv.display_refresh_hz = nullptr;
    }
    std::mutex video_mu;
    i32 client_w{320}, client_h{249};
    std::atomic<int> frames_presented{0};

    /// MFGetService(@p obj, @p service, @p iid): one reference or 0, @p h the HRESULT.
    GuestAddr get_service(GuestAddr obj, const MfGuid& service, const MfGuid& iid, u32& h) {
        const GuestAddr riid = put_guid(ms::IID_IMFGetService), o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        h = mgr.runtime().query(marshaler, obj, riid, o);
        if (h != 0) return 0;
        const GuestAddr gs = static_cast<GuestAddr>(rd_ptr(o));
        const GuestAddr r = out_call(gs, SsGetService, {put_guid(service), put_guid(iid)}, &h);
        rel(gs);
        return r;
    }
    GuestAddr rqi(GuestAddr p, const MfGuid& iid, u32* h_out = nullptr) {
        const GuestAddr o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        const u32 h = mgr.runtime().query(marshaler, p, put_guid(iid), o);
        if (h_out) *h_out = h;
        return h == 0 ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
    }
    static std::string f3(float v) { return fmt("%.3f", static_cast<double>(v)); }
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
        (void)marshaler.write_u32(at, b);
        return at;
    }

    // ---- rp_partial ---------------------------------------------------------------
    struct RpCase {
        GuestAddr src{0}, pd{0}, topo{0};
        std::vector<GuestAddr> acts;
    };
    /// Every selected stream of @p file: video into @p video_act (when set),
    /// audio into @p audio_act (when set); others deselected.
    RpCase rp_partial(const std::string& file, GuestAddr video_act, GuestAddr audio_act) {
        RpCase c;
        Opened o = open(file);
        EXPECT_EQ(o.hr, 0u) << file;
        c.src = o.cell;
        c.pd = out_call(c.src, SrcCreatePD, {});
        const GuestAddr to = out_ptr();
        EXPECT_EQ(mf_create_topology(mgr, marshaler, to), S_OK_HR);
        c.topo = static_cast<GuestAddr>(rd_ptr(to));
        const GuestAddr cnt = alloc(4);
        (void)call_slot(c.pd, PdCount, {cnt});
        for (u32 i = 0; i < rd32(cnt); ++i) {
            const GuestAddr ps = out_ptr(), psd = out_ptr();
            (void)marshaler.write_u32(ps, 0);
            if (call_slot(c.pd, PdByIndex, {i, ps, psd}) != 0) continue;
            const GuestAddr sd = static_cast<GuestAddr>(rd_ptr(psd));
            if (!rd32(ps)) {
                rel(sd);
                continue;
            }
            const GuestAddr h = out_call(sd, SdGetHandler, {});
            const GuestAddr g = alloc(16);
            (void)call_slot(h, HMajor, {g});
            MfGuid major{};
            (void)MfAttributeStore::read_guid(marshaler, g, major);
            rel(h);
            const GuestAddr act = major == MFMediaType_Video ? video_act : major == MFMediaType_Audio ? audio_act : 0;
            if (!act) {
                (void)call_slot(c.pd, 36 /* DeselectStream */, {i});
                rel(sd);
                continue;
            }
            mgr.runtime().add_ref(marshaler, act);
            c.acts.push_back(act);
            const GuestAddr no = out_ptr();
            EXPECT_EQ(mf_create_topology_node(mgr, marshaler, 1, no), S_OK_HR);
            const GuestAddr sn = static_cast<GuestAddr>(rd_ptr(no));
            EXPECT_EQ(call_slot(sn, AttrSetUnknown, {put_guid(ms::MF_TOPONODE_SOURCE), c.src}), 0u);
            EXPECT_EQ(call_slot(sn, AttrSetUnknown, {put_guid(ms::MF_TOPONODE_PRESENTATION_DESCRIPTOR), c.pd}), 0u);
            EXPECT_EQ(call_slot(sn, AttrSetUnknown, {put_guid(ms::MF_TOPONODE_STREAM_DESCRIPTOR), sd}), 0u);
            EXPECT_EQ(mf_create_topology_node(mgr, marshaler, 0, no), S_OK_HR);
            const GuestAddr on = static_cast<GuestAddr>(rd_ptr(no));
            EXPECT_EQ(call_slot(on, NSetObject, {act}), 0u);
            EXPECT_EQ(call_slot(c.topo, TAddNode, {sn}), 0u);
            EXPECT_EQ(call_slot(c.topo, TAddNode, {on}), 0u);
            EXPECT_EQ(call_slot(sn, NConnect, {0, on, 0}), 0u);
            rel(sn);
            rel(on);
            rel(sd);
        }
        return c;
    }
    /// rp_sinks_free: ShutdownObject on each activate, then the source.
    void rp_free(RpCase& c) {
        for (GuestAddr a : c.acts) {
            (void)call_slot(a, 34 /* IMFActivate::ShutdownObject */, {});
            rel(a);
        }
        rel(c.topo);
        rel(c.pd);
        if (c.src) {
            (void)call_slot(c.src, SrcShutdown, {});
            rel(c.src);
        }
        c = RpCase{};
    }

    // ---- rp_full_topology (resolved_rows + the renderer's input type) ----------------
    std::string gname(const MfGuid& g) {
        static const std::vector<std::pair<MfGuid, const char*>> names = {
            {mft::CLSID_CMSH264DecoderMFT, "CLSID_CMSH264DecoderMFT"}, {mft::CLSID_MSAACDecMFT, "CLSID_MSAACDecMFT"},
            {mft::CLSID_CColorConvertDMO, "CLSID_CColorConvertDMO"},
            {mft::CLSID_CResamplerMediaObject, "CLSID_CResamplerMediaObject"},
            {mft::CLSID_VideoProcessorMFT, "CLSID_VideoProcessorMFT"},
            {ms::MF_TOPOLOGY_RESOLUTION_STATUS, "MF_TOPOLOGY_RESOLUTION_STATUS"},
            {ms::MF_TOPONODE_MARKIN_HERE, "MF_TOPONODE_MARKIN_HERE"}, {ms::MF_TOPONODE_MARKOUT_HERE, "MF_TOPONODE_MARKOUT_HERE"},
            {ms::MF_TOPONODE_MEDIASTART, "MF_TOPONODE_MEDIASTART"}, {ms::MF_TOPONODE_SOURCE, "MF_TOPONODE_SOURCE"},
            {ms::MF_TOPONODE_PRESENTATION_DESCRIPTOR, "MF_TOPONODE_PRESENTATION_DESCRIPTOR"},
            {ms::MF_TOPONODE_STREAM_DESCRIPTOR, "MF_TOPONODE_STREAM_DESCRIPTOR"}, {ms::MF_TOPONODE_STREAMID, "MF_TOPONODE_STREAMID"},
            {ms::MF_TOPONODE_DECODER, "MF_TOPONODE_DECODER"}, {ms::MF_TOPONODE_TRANSFORM_OBJECTID, "MF_TOPONODE_TRANSFORM_OBJECTID"},
            {ms::MF_TOPONODE_D3DAWARE, "MF_TOPONODE_D3DAWARE"},
            {MFMediaType_Video, "MFMediaType_Video"}, {MFMediaType_Audio, "MFMediaType_Audio"},
            {MF_MT_MAJOR_TYPE, "MF_MT_MAJOR_TYPE"}, {MF_MT_SUBTYPE, "MF_MT_SUBTYPE"},
            {MF_MT_AUDIO_AVG_BYTES_PER_SECOND, "MF_MT_AUDIO_AVG_BYTES_PER_SECOND"},
            {MF_MT_AUDIO_BLOCK_ALIGNMENT, "MF_MT_AUDIO_BLOCK_ALIGNMENT"},
            {MF_MT_AUDIO_NUM_CHANNELS, "MF_MT_AUDIO_NUM_CHANNELS"},
            {MF_MT_AUDIO_SAMPLES_PER_SECOND, "MF_MT_AUDIO_SAMPLES_PER_SECOND"},
            {MF_MT_AUDIO_PREFER_WAVEFORMATEX, "MF_MT_AUDIO_PREFER_WAVEFORMATEX"},
            {MF_MT_ALL_SAMPLES_INDEPENDENT, "MF_MT_ALL_SAMPLES_INDEPENDENT"},
            {MF_MT_AUDIO_BITS_PER_SAMPLE, "MF_MT_AUDIO_BITS_PER_SAMPLE"},
            {MF_MT_AUDIO_CHANNEL_MASK, "MF_MT_AUDIO_CHANNEL_MASK"},
            {MF_MT_FRAME_SIZE, "MF_MT_FRAME_SIZE"}, {MF_MT_FRAME_RATE, "MF_MT_FRAME_RATE"},
            {MF_MT_PIXEL_ASPECT_RATIO, "MF_MT_PIXEL_ASPECT_RATIO"}, {MF_MT_INTERLACE_MODE, "MF_MT_INTERLACE_MODE"},
            {MF_MT_DEFAULT_STRIDE, "MF_MT_DEFAULT_STRIDE"}, {MF_MT_FIXED_SIZE_SAMPLES, "MF_MT_FIXED_SIZE_SAMPLES"},
            {MF_MT_SAMPLE_SIZE, "MF_MT_SAMPLE_SIZE"}, {MF_MT_AVG_BITRATE, "MF_MT_AVG_BITRATE"},
            {mft::MF_MT_COMPRESSED, "MF_MT_COMPRESSED"}, {MF_MT_AVG_BIT_ERROR_RATE, "MF_MT_AVG_BIT_ERROR_RATE"},
            {mft::MF_MT_VIDEO_ROTATION, "MF_MT_VIDEO_ROTATION"},
        };
        for (const auto& [k, n] : names)
            if (k == g) return n;
        return reader_guid_name(g);
    }
    std::string value_text(const Item& it) {
        switch (it.vt) {
            case kVtUi4: return fmt("u32=%u", it.u32v);
            case kVtUi8: return fmt("u64=%u,%u", static_cast<u32>(it.u64v >> 32), static_cast<u32>(it.u64v));
            case kVtUnknown: return "unknown";
            case 72: {
                const std::string n = gname(it.guid);
                return "guid=" + (n[0] == '{' ? std::string("unnamed") : n);
            }
            default: return fmt("vt=%u", it.vt);
        }
    }
    void dump_attrs(const std::string& prefix, const std::vector<Item>& items, std::vector<std::string>& got) {
        got.push_back(fmt("%s count -> 00000000 %zu", prefix.c_str(), items.size()));
        for (const auto& it : items) got.push_back(prefix + " " + gname(it.key) + " -> 00000000 " + value_text(it));
    }
    std::vector<Item> type_items(GuestAddr t) {
        auto obj = mgr.table().find_as<MfAttributeObject>(t);
        return obj ? obj->attrs.items() : std::vector<Item>{};
    }
    std::string type_text(GuestAddr t) {
        if (!t) return "NULL";
        const auto it = type_items(t);
        const MfGuid major = mfconv::get_guid(it, MF_MT_MAJOR_TYPE).value_or(MfGuid{});
        const std::string sub = gname(mfconv::get_guid(it, MF_MT_SUBTYPE).value_or(MfGuid{}));
        if (major == MFMediaType_Video) {
            const u64 fs = mfconv::get_u64(it, MF_MT_FRAME_SIZE).value_or(0);
            return fmt("%s %ux%u", sub.c_str(), static_cast<u32>(fs >> 32), static_cast<u32>(fs));
        }
        auto u = [&](const MfGuid& k) { return mfconv::get_u32(it, k).value_or(0); };
        return fmt("%s %u Hz %u ch %u bit", sub.c_str(), u(MF_MT_AUDIO_SAMPLES_PER_SECOND), u(MF_MT_AUDIO_NUM_CHANNELS),
                   u(MF_MT_AUDIO_BITS_PER_SAMPLE));
    }
    std::string node_name(const std::shared_ptr<MfTopologyNodeObject>& n) {
        static const char* kinds[] = {"MF_TOPOLOGY_OUTPUT_NODE", "MF_TOPOLOGY_SOURCESTREAM_NODE",
                                      "MF_TOPOLOGY_TRANSFORM_NODE", "MF_TOPOLOGY_TEE_NODE"};
        std::string s = kinds[n->type()];
        if (n->type() != static_cast<u32>(MfNodeType::Transform)) return s;
        // The probe's node name (mf_m6_loader_sections.c): the transform's
        // GetAttributes MFT_TRANSFORM_CLSID_Attribute, else the node's
        // MF_TOPONODE_TRANSFORM_OBJECTID, else "(IMFVideoProcessorControl)"
        // when the object answers it. Its GetAttributes and QI reach an
        // application transform's call log like the session's own calls.
        const GuestAddr obj = n->object();
        MfGuid clsid{};
        if (const GuestAddr x = rqi(obj, ms::IID_IMFTransform)) {
            const GuestAddr ao = out_ptr();
            (void)marshaler.write_ptr(ao, 0);
            if (call_slot(x, 8 /* GetAttributes */, {ao}) == 0 && rd_ptr(ao)) {
                const GuestAddr a = static_cast<GuestAddr>(rd_ptr(ao));
                const GuestAddr g = alloc(16);
                if (call_slot(a, 10 /* GetGUID */, {put_guid(mft::MFT_TRANSFORM_CLSID_Attribute), g}) == 0)
                    (void)MfAttributeStore::read_guid(marshaler, g, clsid);
                rel(a);
            }
            rel(x);
        }
        if (clsid == MfGuid{})
            if (const auto id = n->attrs.get(ms::MF_TOPONODE_TRANSFORM_OBJECTID)) clsid = id->guid;
        if (clsid == MfGuid{} && obj)
            if (const GuestAddr vpc = rqi(obj, mfsrc::kIidIMFVideoProcessorControl)) {
                rel(vpc);
                return s + " GUID_NULL (IMFVideoProcessorControl)";
            }
        return s + " " + gname(clsid);
    }
    void full_topology(Sess& s, const std::string& tag, std::vector<std::string>& got) {
        const GuestAddr o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        const u32 h = is64 ? call_slot(s.cell, SFullTopology, {1, 0, o}) : call_slot(s.cell, SFullTopology, {1, 0, 0, o});
        got.push_back(fmt("%s GetFullTopology(CURRENT) -> %08x", tag.c_str(), h));
        const GuestAddr topo = h == 0 ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
        auto t = mgr.table().find_as<MfTopologyObject>(topo);
        if (!t) return;
        const std::string p = tag + " full";
        const auto nodes = t->nodes();
        got.push_back(fmt("%s nodes: %zu", p.c_str(), nodes.size()));
        const auto st = t->attrs.get(ms::MF_TOPOLOGY_RESOLUTION_STATUS);
        got.push_back(st ? fmt("%s MF_TOPOLOGY_RESOLUTION_STATUS -> 00000000 %u", p.c_str(), st->u32v)
                         : p + " MF_TOPOLOGY_RESOLUTION_STATUS -> c00d36e6 unchanged");
        dump_attrs(p + " topology attrs", t->attrs.items(), got);
        GuestAddr renderer_type = 0;
        for (usize i = 0; i < nodes.size(); ++i) {
            const auto& n = nodes[i];
            const auto ins = n->inputs(), outs = n->outputs();
            got.push_back(fmt("%s node %zu: %s in=%zu out=%zu", p.c_str(), i, node_name(n).c_str(), ins.size(), outs.size()));
            dump_attrs(fmt("%s node %zu attrs", p.c_str(), i), n->attrs.items(), got);
            const GuestAddr cell = mgr.table().primary_cell(*n);
            for (u32 k = 0; k < outs.size(); ++k) {
                const GuestAddr to = out_ptr();
                const u32 th = mf_get_topo_node_current_type(mgr, marshaler, cell, k, 1, to);
                const GuestAddr ty = th == 0 ? static_cast<GuestAddr>(rd_ptr(to)) : 0;
                got.push_back(fmt("%s node %zu output %u current type -> %08x %s", p.c_str(), i, k, th, type_text(ty).c_str()));
                rel(ty);
                if (outs[k].peer)
                    for (usize j = 0; j < nodes.size(); ++j)
                        if (mgr.table().primary_cell(*nodes[j]) == outs[k].peer)
                            got.push_back(fmt("%s node %zu output %u -> node %zu input %u", p.c_str(), i, k, j, outs[k].peer_index));
            }
            for (u32 k = 0; k < ins.size(); ++k) {
                const GuestAddr to = out_ptr();
                const u32 th = mf_get_topo_node_current_type(mgr, marshaler, cell, k, 0, to);
                const GuestAddr ty = th == 0 ? static_cast<GuestAddr>(rd_ptr(to)) : 0;
                got.push_back(fmt("%s node %zu input %u current type -> %08x %s", p.c_str(), i, k, th, type_text(ty).c_str()));
                if (n->type() == static_cast<u32>(MfNodeType::Output) && ty && !renderer_type) renderer_type = ty;
                else rel(ty);
            }
        }
        if (renderer_type) {
            dump_attrs(tag + " renderer input type", type_items(renderer_type), got);
            rel(renderer_type);
        }
        rel(topo);
    }
    void rate_rows(Sess& s, const std::string& tag, std::vector<std::string>& got) {
        u32 h = 0;
        const GuestAddr rs_ = get_service(s.cell, ms::MF_RATE_CONTROL_SERVICE, ms::IID_IMFRateSupport, h);
        got.push_back(fmt("%s rate support -> %08x", tag.c_str(), h));
        if (!rs_) return;
        auto one = [&](const char* name, u32 slot, u64 dir, u64 thin) {
            const GuestAddr r = put_f(-99.0f);
            const u32 x = call_slot(rs_, slot, {dir, thin, r});
            got.push_back(fmt("%s %s -> %08x %s", tag.c_str(), name, x, f3(rdf(r)).c_str()));
        };
        one("GetFastestRate(forward)", RsFastest, 0, 0);
        one("GetFastestRate(forward, thin)", RsFastest, 0, 1);
        one("GetSlowestRate(forward)", RsSlowest, 0, 0);
        one("GetFastestRate(reverse)", RsFastest, 1, 0);
        for (float want : {2.0f, 8.0f}) {
            const GuestAddr r = put_f(-99.0f);
            u32 bits = 0;
            std::memcpy(&bits, &want, 4);
            cpu.sse.xmm[2].u32_[0] = bits;
            const u32 x = call_slot(rs_, RsIsRate, {0, bits, r});
            got.push_back(fmt("%s IsRateSupported(%.1f) -> %08x %s", tag.c_str(), static_cast<double>(want), x, f3(rdf(r)).c_str()));
        }
        rel(rs_);
    }
    void set_rate(Sess& s, const std::string& tag, float rate, std::vector<std::string>& got) {
        u32 h = 0;
        const GuestAddr rc = get_service(s.cell, ms::MF_RATE_CONTROL_SERVICE, ms::IID_IMFRateControl, h);
        if (!rc) {
            got.push_back(fmt("%s rate control -> %08x", tag.c_str(), h));
            return;
        }
        const usize mk = s.types.size();
        u32 bits = 0;
        std::memcpy(&bits, &rate, 4);
        cpu.sse.xmm[2].u32_[0] = bits;
        const u32 x = call_slot(rc, RcSetRate, {0, bits});
        got.push_back(fmt("%s SetRate(%.1f) -> %08x", tag.c_str(), static_cast<double>(rate), x));
        if (x == 0) EXPECT_TRUE(run_until(s, ms::kMESessionRateChanged, mk, true)) << tag;
        rel(rc);
    }
    u32 start_at(Sess& s, i64 t, bool current_position) { return current_position ? start_empty(s) : start_i8(s, t); }
};

}  // namespace vitreo::winapi::mfsessiontest
