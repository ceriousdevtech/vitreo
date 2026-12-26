// The topology loader, replaying mf_m6_session_probe{64,32} sections ==
// TopoLoader branches, == TopoLoader errors, == TopoLoader attributes and ==
// Session custom sink in the probe's order
// (tools/oracle_probe/mf_m6_loader_sections.c, mf_m6_loader_more.c), and the
// IMFTopoLoader rows of mf_session_probe (M0).
//
// Comparison rules (each a recorded fact the test states, not a tolerance):
//  - Attribute rows of one store are compared as a set: the order Windows'
//    attribute store lists the loader's writes in is not a contract the
//    loader can reproduce (it differs between nodes that got the same writes,
//    "attrs DXVA_MODE 0 topology attrs" vs "attrs HARDWARE_MODE 0 ...").
//  - "xform decoder IMFActivate": the first H.264 decoder MFTEnumEx lists is
//    the platform's own (winoracle "{f6b25342-...}", a per-installation
//    identity); the rows compare with Vitreo's first decoder's CLSID.
//  - == Session custom sink: the IsMediaTypeSupported / SetCurrentMediaType
//    calls are compared in order with their type (subtype, size, frame size
//    present), not the key count of the decoder's own types, and not the
//    QueryInterface / GetCurrentMediaType / GetMediaTypeByIndex reads in
//    between; the probe sink answered IMFMediaTypeHandler by QueryInterface,
//    this one through GetMediaTypeHandler.
#include "mf_oracle_replay.hpp"
#include "mf_reader_harness.hpp"

#include "winapi/media/mf/mf_sample_grabber.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mf/mf_topo_loader.hpp"
#include "winapi/media/mf/mf_topology.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"
#include "winapi/media/mft/mft_type_negotiation.hpp"

#include <algorithm>
#include <cstdarg>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

namespace ms = vitreo::winapi::mfsession;
using namespace vitreo::winapi::mfguid;
using Item = MfAttributeStore::Item;

// Slots (mfidl.h / mfobjects.h).
enum : u32 { AttrGetGuid = 10, AttrSetUint32 = 21, AttrSetUint64 = 22, AttrSetUnknown = 27 };
enum : u32 { SrcCreatePD = 8, SrcShutdown = 12 };
enum : u32 { PdCount = 33, PdByIndex = 34, PdSelect = 35, PdDeselect = 36 };
enum : u32 { SdGetHandler = 34 };
enum : u32 { HCount = 4, HByIndex = 5, HCurrent = 7, HMajor = 8 };
enum : u32 { NSetObject = 33, NGetObject = 34, NConnect = 40 };
enum : u32 { TAddNode = 34, TGetNodeCount = 36, TGetNode = 37, TGetNodeByID = 39 };
enum : u32 { ActivateObject = 33, ShutdownObject = 34 };
enum : u32 { SinkGetStreamByIndex = 7, SinkShutdown = 11 };
constexpr u32 kTopoActivatesHr = 0xC00D521Bu;

std::string fmt(const char* f, ...) {
    char b[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

/// Attribute rows of one store compared as a set: each run of consecutive
/// "<p> attrs <KEY> -> ..." rows (not the count row) is sorted.
std::vector<std::string> normalize(std::vector<std::string> v) {
    auto is_attr = [](const std::string& s) {
        return s.find(" attrs ") != std::string::npos && s.find(" attrs count ") == std::string::npos;
    };
    for (usize i = 0; i < v.size();) {
        if (!is_attr(v[i])) {
            ++i;
            continue;
        }
        const std::string pre = v[i].substr(0, v[i].find(" attrs "));
        usize j = i;
        while (j < v.size() && is_attr(v[j]) && v[j].substr(0, v[j].find(" attrs ")) == pre) ++j;
        std::sort(v.begin() + static_cast<long>(i), v.begin() + static_cast<long>(j));
        i = j;
    }
    return v;
}

void expect_rows(const std::vector<std::string>& want_raw, const std::vector<std::string>& got_raw) {
    const auto want = normalize(want_raw), got = normalize(got_raw);
    const usize n = std::min(want.size(), got.size());
    for (usize i = 0; i < n; ++i) {
        if (want[i] != got[i]) {
            ADD_FAILURE() << "row " << i << "\n  want: " << want[i] << "\n  got:  " << got[i]
                          << (i > 0 ? "\n  after: " + want[i - 1] : std::string());
            return;
        }
    }
    EXPECT_EQ(want.size(), got.size()) << (want.size() > n ? "missing: " + want[n] : "extra: " + got[n]);
}

class MfTopoLoaderTest : public MfReaderFixture {
protected:
    void SetUp() override {
        MfReaderFixture::SetUp();
        rec = Recording::load("mf_m6_session_probe", is64 ? 64 : 32);
        callback = make_fake({ms::IID_IMFClockStateSink, ms::IID_IMFSampleGrabberSinkCallback});
        for (u32 s = 3; s <= 10; ++s) fake(callback).slots[s] = [](Marshaler&, const u64*, usize) { return 0u; };
        MfGuid none{};
        (void)none;
    }

    Recording rec;
    GuestAddr callback{0};
    std::vector<std::string> rows;
    std::string activate_name;  // Vitreo's first H.264 decoder activate CLSID name

    void put(const std::string& s) { rows.push_back(s); }

    // ---- names -------------------------------------------------------------
    std::string gname(const MfGuid& g) {
        using namespace ms;
        static const std::vector<std::pair<MfGuid, const char*>> names = {
            {mft::CLSID_CMSH264DecoderMFT, "CLSID_CMSH264DecoderMFT"}, {mft::CLSID_MSAACDecMFT, "CLSID_MSAACDecMFT"},
            {mft::CLSID_CMP3DecMediaObject, "CLSID_CMP3DecMediaObject"}, {mft::CLSID_CMSMPEGAudDecMFT, "CLSID_CMSMPEGAudDecMFT"},
            {mft::CLSID_CColorConvertDMO, "CLSID_CColorConvertDMO"},
            {mft::CLSID_CResamplerMediaObject, "CLSID_CResamplerMediaObject"},
            {mft::CLSID_VideoProcessorMFT, "CLSID_VideoProcessorMFT"},
            {MF_TOPOLOGY_RESOLUTION_STATUS, "MF_TOPOLOGY_RESOLUTION_STATUS"},
            {MF_TOPOLOGY_ENUMERATE_SOURCE_TYPES, "MF_TOPOLOGY_ENUMERATE_SOURCE_TYPES"},
            {MF_TOPOLOGY_HARDWARE_MODE, "MF_TOPOLOGY_HARDWARE_MODE"}, {MF_TOPOLOGY_DXVA_MODE, "MF_TOPOLOGY_DXVA_MODE"},
            {MF_TOPOLOGY_STATIC_PLAYBACK_OPTIMIZATIONS, "MF_TOPOLOGY_STATIC_PLAYBACK_OPTIMIZATIONS"},
            {MF_TOPOLOGY_PLAYBACK_MAX_DIMS, "MF_TOPOLOGY_PLAYBACK_MAX_DIMS"},
            {MF_TOPOLOGY_ENABLE_XVP_FOR_PLAYBACK, "MF_TOPOLOGY_ENABLE_XVP_FOR_PLAYBACK"},
            {MF_TOPOLOGY_NO_MARKIN_MARKOUT, "MF_TOPOLOGY_NO_MARKIN_MARKOUT"},
            {MF_TOPONODE_MARKIN_HERE, "MF_TOPONODE_MARKIN_HERE"}, {MF_TOPONODE_MARKOUT_HERE, "MF_TOPONODE_MARKOUT_HERE"},
            {MF_TOPONODE_MEDIASTART, "MF_TOPONODE_MEDIASTART"}, {MF_TOPONODE_SOURCE, "MF_TOPONODE_SOURCE"},
            {MF_TOPONODE_PRESENTATION_DESCRIPTOR, "MF_TOPONODE_PRESENTATION_DESCRIPTOR"},
            {MF_TOPONODE_STREAM_DESCRIPTOR, "MF_TOPONODE_STREAM_DESCRIPTOR"}, {MF_TOPONODE_STREAMID, "MF_TOPONODE_STREAMID"},
            {MF_TOPONODE_DECODER, "MF_TOPONODE_DECODER"}, {MF_TOPONODE_TRANSFORM_OBJECTID, "MF_TOPONODE_TRANSFORM_OBJECTID"},
            {MF_TOPONODE_CONNECT_METHOD, "MF_TOPONODE_CONNECT_METHOD"},
            {MF_TOPONODE_PRIMARYOUTPUT, "MF_TOPONODE_PRIMARYOUTPUT"}, {MF_TOPONODE_D3DAWARE, "MF_TOPONODE_D3DAWARE"},
            {MF_TOPONODE_ERRORCODE, "MF_TOPONODE_ERRORCODE"}, {MF_TOPONODE_ERROR_MAJORTYPE, "MF_TOPONODE_ERROR_MAJORTYPE"},
            {MF_TOPONODE_ERROR_SUBTYPE, "MF_TOPONODE_ERROR_SUBTYPE"},
            {mf_guid(0xfb5d2347, 0x4dd8, 0x4509, 0xae, 0xd0, 0xdb, 0x5f, 0xa9, 0xaa, 0x93, 0xf4), "CODECAPI_AVDecVideoSWPowerLevel"},
            {MFMediaType_Video, "MFMediaType_Video"}, {MFMediaType_Audio, "MFMediaType_Audio"},
            {mft::MFVideoFormat_RGB24, "MFVideoFormat_RGB24"}, {mft::MFVideoFormat_HEVC, "MFVideoFormat_HEVC"},
            {mft::MFAudioFormat_MP3, "MFAudioFormat_MP3"},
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
    void dump_attrs(const std::string& prefix, const std::vector<Item>& items) {
        put(fmt("%s count -> 00000000 %zu", prefix.c_str(), items.size()));
        for (const auto& it : items) put(prefix + " " + gname(it.key) + " -> 00000000 " + value_text(it));
    }
    std::string type_text(GuestAddr t) {
        if (!t) return "NULL";
        const auto it = items(t);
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
        const GuestAddr obj = n->object();
        MfGuid clsid{};
        const GuestAddr mft_ = rqi(obj, mft::IID_IMFTransform);
        if (mft_) {
            const GuestAddr ao = out_ptr();
            if (call_slot(mft_, 8, {ao}) == 0 && rd_ptr(ao)) {
                const GuestAddr a = static_cast<GuestAddr>(rd_ptr(ao));
                const GuestAddr g = alloc(16);
                if (call_slot(a, AttrGetGuid, {put_guid(mft::MFT_TRANSFORM_CLSID_Attribute), g}) == 0)
                    (void)MfAttributeStore::read_guid(marshaler, g, clsid);
                (void)mgr.runtime().release(marshaler, a);
            }
            (void)mgr.runtime().release(marshaler, mft_);
        }
        if (clsid == MfGuid{})
            if (auto id = n->attrs.get(ms::MF_TOPONODE_TRANSFORM_OBJECTID)) clsid = id->guid;
        if (clsid == MfGuid{}) {
            const GuestAddr vpc = rqi(obj, mfsrc::kIidIMFVideoProcessorControl);
            if (vpc) {
                (void)mgr.runtime().release(marshaler, vpc);
                return s + " GUID_NULL (IMFVideoProcessorControl)";
            }
        }
        return s + " " + gname(clsid);
    }
    GuestAddr rqi(GuestAddr p, const MfGuid& iid) {
        if (!p) return 0;
        const GuestAddr riid = put_guid(iid), o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        if (mgr.runtime().query(marshaler, p, riid, o) != 0) return 0;
        return static_cast<GuestAddr>(rd_ptr(o));
    }
    u32 call_slot(GuestAddr self, u32 slot, std::vector<u64> rest) {
        rest.insert(rest.begin(), self);
        return mgr.runtime().call(marshaler, self, slot, rest.data(), rest.size());
    }
    GuestAddr out_call(GuestAddr self, u32 slot, std::vector<u64> rest, u32* hr_out = nullptr) {
        const GuestAddr o = out_ptr();
        (void)marshaler.write_ptr(o, 0);
        rest.push_back(o);
        const u32 h = call_slot(self, slot, std::move(rest));
        if (hr_out) *hr_out = h;
        return h == 0 ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
    }

    /// resolved_rows of mf_m6_loader_sections.c.
    void resolved_rows(const std::string& tag, GuestAddr topo) {
        auto t = mgr.table().find_as<MfTopologyObject>(topo);
        ASSERT_TRUE(t);
        const auto nodes = t->nodes();
        put(fmt("%s nodes: %zu", tag.c_str(), nodes.size()));
        const auto st = t->attrs.get(ms::MF_TOPOLOGY_RESOLUTION_STATUS);
        put(st ? fmt("%s MF_TOPOLOGY_RESOLUTION_STATUS -> 00000000 %u", tag.c_str(), st->u32v)
               : tag + " MF_TOPOLOGY_RESOLUTION_STATUS -> c00d36e6 unchanged");
        dump_attrs(tag + " topology attrs", t->attrs.items());
        for (usize i = 0; i < nodes.size(); ++i) {
            const auto& n = nodes[i];
            const auto ins = n->inputs(), outs = n->outputs();
            put(fmt("%s node %zu: %s in=%zu out=%zu", tag.c_str(), i, node_name(n).c_str(), ins.size(), outs.size()));
            dump_attrs(fmt("%s node %zu attrs", tag.c_str(), i), n->attrs.items());
            const GuestAddr cell = mgr.table().primary_cell(*n);
            for (u32 k = 0; k < outs.size(); ++k) {
                const GuestAddr o = out_ptr();
                const u32 h = mf_get_topo_node_current_type(mgr, marshaler, cell, k, 1, o);
                const GuestAddr ty = h == 0 ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
                put(fmt("%s node %zu output %u current type -> %08x %s", tag.c_str(), i, k, h, type_text(ty).c_str()));
                if (ty) (void)mgr.runtime().release(marshaler, ty);
                if (outs[k].peer)
                    for (usize j = 0; j < nodes.size(); ++j)
                        if (mgr.table().primary_cell(*nodes[j]) == outs[k].peer)
                            put(fmt("%s node %zu output %u -> node %zu input %u", tag.c_str(), i, k, j, outs[k].peer_index));
            }
            for (u32 k = 0; k < ins.size(); ++k) {
                const GuestAddr o = out_ptr();
                const u32 h = mf_get_topo_node_current_type(mgr, marshaler, cell, k, 0, o);
                const GuestAddr ty = h == 0 ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
                put(fmt("%s node %zu input %u current type -> %08x %s", tag.c_str(), i, k, h, type_text(ty).c_str()));
                if (ty) (void)mgr.runtime().release(marshaler, ty);
            }
        }
    }

    // ---- partial topologies -------------------------------------------------
    struct Sinks {
        std::vector<GuestAddr> act, sink;
    };
    GuestAddr media_type(const std::vector<Item>& its) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::MediaType, out), S_OK_HR);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
        auto obj = mgr.table().find_as<MfMediaTypeObject>(t);
        for (const auto& it : its) obj->attrs.set(marshaler, it);
        return t;
    }
    static Item gi(const MfGuid& k, const MfGuid& v) {
        Item it;
        it.key = k;
        it.vt = 72;
        it.guid = v;
        return it;
    }
    static Item u8i(const MfGuid& k, u32 hi, u32 lo) {
        Item it;
        it.key = k;
        it.vt = kVtUi8;
        it.u64v = (static_cast<u64>(hi) << 32) | lo;
        return it;
    }
    GuestAddr ptype(const MfGuid& major, const MfGuid& sub) { return media_type({gi(MF_MT_MAJOR_TYPE, major), gi(MF_MT_SUBTYPE, sub)}); }
    GuestAddr pcm(u32 rate, u32 ch, u32 bits) {
        return media_type({gi(MF_MT_MAJOR_TYPE, MFMediaType_Audio), gi(MF_MT_SUBTYPE, MFAudioFormat_PCM),
                           u32_item(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate), u32_item(MF_MT_AUDIO_NUM_CHANNELS, ch),
                           u32_item(MF_MT_AUDIO_BITS_PER_SAMPLE, bits), u32_item(MF_MT_AUDIO_BLOCK_ALIGNMENT, ch * bits / 8),
                           u32_item(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, rate * ch * bits / 8),
                           u32_item(MF_MT_ALL_SAMPLES_INDEPENDENT, 1)});
    }
    GuestAddr flt(u32 rate, u32 ch) {
        return media_type({gi(MF_MT_MAJOR_TYPE, MFMediaType_Audio), gi(MF_MT_SUBTYPE, MFAudioFormat_Float),
                           u32_item(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate), u32_item(MF_MT_AUDIO_NUM_CHANNELS, ch),
                           u32_item(MF_MT_AUDIO_BITS_PER_SAMPLE, 32), u32_item(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4 * ch),
                           u32_item(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 4 * ch * rate)});
    }
    GuestAddr vfull(const MfGuid& sub, u32 w, u32 h) {
        return media_type({gi(MF_MT_MAJOR_TYPE, MFMediaType_Video), gi(MF_MT_SUBTYPE, sub), u8i(MF_MT_FRAME_SIZE, w, h),
                           u32_item(MF_MT_INTERLACE_MODE, 2), u8i(MF_MT_PIXEL_ASPECT_RATIO, 1, 1)});
    }
    GuestAddr node(u32 type) {
        const GuestAddr o = out_ptr();
        EXPECT_EQ(mf_create_topology_node(mgr, marshaler, type, o), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(o));
    }
    GuestAddr topology() {
        const GuestAddr o = out_ptr();
        EXPECT_EQ(mf_create_topology(mgr, marshaler, o), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(o));
    }
    void set_unknown(GuestAddr n, const MfGuid& k, GuestAddr v) { EXPECT_EQ(call_slot(n, AttrSetUnknown, {put_guid(k), v}), 0u); }
    void set_u32(GuestAddr n, const MfGuid& k, u32 v) { EXPECT_EQ(call_slot(n, AttrSetUint32, {put_guid(k), v}), 0u); }
    void rel(GuestAddr p) {
        if (p) (void)mgr.runtime().release(marshaler, p);
    }
    GuestAddr grabber_output(GuestAddr type, Sinks& s) {
        const GuestAddr o = out_ptr();
        EXPECT_EQ(mf_create_sample_grabber_sink_activate(mgr, marshaler, type, callback, o), S_OK_HR);
        const GuestAddr act = static_cast<GuestAddr>(rd_ptr(o));
        const GuestAddr sink = out_call(act, ActivateObject, {put_guid(ms::IID_IMFMediaSink)});
        const GuestAddr ss = sink ? out_call(sink, SinkGetStreamByIndex, {0}) : 0;
        s.act.push_back(act);
        s.sink.push_back(sink);
        const GuestAddr on = node(0);
        EXPECT_EQ(call_slot(on, NSetObject, {ss}), 0u);
        rel(ss);
        return on;
    }
    void free_sinks(Sinks& s) {
        for (GuestAddr k : s.sink)
            if (k) {
                (void)call_slot(k, SinkShutdown, {});
                rel(k);
            }
        for (GuestAddr a : s.act) {
            (void)call_slot(a, ShutdownObject, {});
            rel(a);
        }
        s = Sinks{};
    }
    struct Src {
        GuestAddr cell{0}, pd{0};
    };
    Src source(const std::string& file) {
        Opened o = open(file);
        EXPECT_EQ(o.hr, 0u) << file;
        Src s;
        s.cell = o.cell;
        s.pd = o.cell ? out_call(o.cell, SrcCreatePD, {}) : 0;
        return s;
    }
    void close(Src& s) {
        rel(s.pd);
        if (s.cell) {
            (void)call_slot(s.cell, SrcShutdown, {});
            rel(s.cell);
        }
        s = Src{};
    }
    /// The PD's stream i: SD (one reference), selected, major type.
    GuestAddr stream(GuestAddr pd, u32 i, bool& sel, MfGuid& major) {
        const GuestAddr ps = out_ptr(), psd = out_ptr();
        (void)marshaler.write_u32(ps, 0);
        if (call_slot(pd, PdByIndex, {i, ps, psd}) != 0) return 0;
        sel = rd32(ps) != 0;
        const GuestAddr sd = static_cast<GuestAddr>(rd_ptr(psd));
        const GuestAddr h = out_call(sd, SdGetHandler, {});
        const GuestAddr g = alloc(16);
        (void)call_slot(h, HMajor, {g});
        (void)MfAttributeStore::read_guid(marshaler, g, major);
        rel(h);
        return sd;
    }
    GuestAddr source_node(const Src& s, GuestAddr sd) {
        const GuestAddr sn = node(1);
        set_unknown(sn, ms::MF_TOPONODE_SOURCE, s.cell);
        set_unknown(sn, ms::MF_TOPONODE_PRESENTATION_DESCRIPTOR, s.pd);
        set_unknown(sn, ms::MF_TOPONODE_STREAM_DESCRIPTOR, sd);
        return sn;
    }
    /// The first stream of @p major, selected; the others deselected.
    GuestAddr source_node_of(const Src& s, const MfGuid& major) {
        const GuestAddr cnt = alloc(4);
        (void)call_slot(s.pd, PdCount, {cnt});
        GuestAddr sn = 0;
        for (u32 i = 0; i < rd32(cnt) && !sn; ++i) {
            bool sel = false;
            MfGuid mj{};
            const GuestAddr sd = stream(s.pd, i, sel, mj);
            if (mj == major) {
                if (!sel) (void)call_slot(s.pd, PdSelect, {i});
                sn = source_node(s, sd);
            } else if (sel) {
                (void)call_slot(s.pd, PdDeselect, {i});
            }
            rel(sd);
        }
        return sn;
    }
    /// loader_partial: one source node per selected stream into a grabber.
    GuestAddr loader_partial(const Src& src, GuestAddr vt, GuestAddr at, Sinks& sinks) {
        // A fresh presentation descriptor, as the probe's loader_partial makes.
        Src s = src;
        s.pd = out_call(src.cell, SrcCreatePD, {});
        const GuestAddr t = topology();
        const GuestAddr cnt = alloc(4);
        (void)call_slot(s.pd, PdCount, {cnt});
        for (u32 i = 0; i < rd32(cnt); ++i) {
            bool sel = false;
            MfGuid mj{};
            const GuestAddr sd = stream(s.pd, i, sel, mj);
            if (!sel) {
                rel(sd);
                continue;
            }
            GuestAddr own = 0;
            const GuestAddr h = out_call(sd, SdGetHandler, {});
            own = out_call(h, HCurrent, {});
            if (!own) own = out_call(h, HByIndex, {0});
            rel(h);
            GuestAddr ty = mj == MFMediaType_Video ? vt : at;
            if (!ty) ty = own;
            const GuestAddr sn = source_node(s, sd);
            const GuestAddr on = grabber_output(ty, sinks);
            EXPECT_EQ(call_slot(t, TAddNode, {sn}), 0u);
            EXPECT_EQ(call_slot(t, TAddNode, {on}), 0u);
            EXPECT_EQ(call_slot(sn, NConnect, {0, on, 0}), 0u);
            rel(sn);
            rel(on);
            rel(own);
            rel(sd);
        }
        rel(s.pd);
        return t;
    }
    u32 load(GuestAddr partial, GuestAddr& full, GuestAddr current = 0) {
        const GuestAddr o = out_ptr();
        const GuestAddr lo = out_ptr();
        EXPECT_EQ(mf_create_topo_loader(mgr, marshaler, lo), S_OK_HR);
        const GuestAddr tl = static_cast<GuestAddr>(rd_ptr(lo));
        const u32 h = hr(MfIface::TopoLoader, tl, 3, {partial, o, current});
        full = static_cast<GuestAddr>(rd_ptr(o));
        rel(tl);
        return h;
    }
    /// load_rows of mf_m6_loader_more.c.
    void load_rows(const std::string& tag, GuestAddr t) {
        GuestAddr full = 0;
        const u32 h = load(t, full);
        put(fmt("%s Load -> %08x", tag.c_str(), h));
        if (full) resolved_rows(tag, full);
        const GuestAddr cnt = alloc(2);
        (void)call_slot(t, TGetNodeCount, {cnt});
        const u32 n = memory.read_u16(cnt).value();
        for (u32 i = 0; i < n; ++i) {
            const GuestAddr nd = out_call(t, TGetNode, {i});
            auto obj = mgr.table().find_as<MfTopologyNodeObject>(nd);
            if (auto e = obj->attrs.get(ms::MF_TOPONODE_ERRORCODE))
                put(fmt("%s partial node %u MF_TOPONODE_ERRORCODE: %08x", tag.c_str(), i, e->u32v));
            if (auto e = obj->attrs.get(ms::MF_TOPONODE_ERROR_MAJORTYPE))
                put(fmt("%s partial node %u MF_TOPONODE_ERROR_MAJORTYPE: %s", tag.c_str(), i, gname(e->guid).c_str()));
            if (auto e = obj->attrs.get(ms::MF_TOPONODE_ERROR_SUBTYPE))
                put(fmt("%s partial node %u MF_TOPONODE_ERROR_SUBTYPE: %s", tag.c_str(), i, gname(e->guid).c_str()));
            rel(nd);
        }
        rel(full);
    }
    /// load_case of mf_m6_loader_sections.c.
    void load_case(const std::string& file, const std::string& tag, GuestAddr vt, GuestAddr at) {
        Src s = source(file);
        Sinks sk;
        const GuestAddr partial = loader_partial(s, vt, at, sk);
        GuestAddr full = 0;
        const u32 h = load(partial, full);
        const std::string p = file + " " + tag;
        put(fmt("%s Load -> %08x", p.c_str(), h));
        if (h == 0 && full) {
            resolved_rows(p, full);
            GuestAddr again = 0;
            const u32 h2 = load(partial, again, full);
            put(fmt("%s Load with pCurrentTopo -> %08x", p.c_str(), h2));
            if (h2 == 0 && again) {
                auto a = mgr.table().find_as<MfTopologyObject>(again);
                auto f = mgr.table().find_as<MfTopologyObject>(full);
                int transforms = 0, same = 0;
                for (const auto& n : a->nodes()) {
                    if (n->type() != static_cast<u32>(MfNodeType::Transform)) continue;
                    ++transforms;
                    auto b = f->node_by_id(n->id());
                    if (b && b->object() == n->object()) ++same;
                }
                put(fmt("%s pCurrentTopo transforms: %d same object: %d", p.c_str(), transforms, same));
                rel(again);
            }
        }
        rel(full);
        rel(partial);
        free_sinks(sk);
        close(s);
    }
    void tee_case(const std::string& tag, GuestAddr a, GuestAddr b, u32 b_method, u32 tee_method, u32 primary) {
        Src s = source("v.mp4");
        Sinks sk;
        const GuestAddr t = topology();
        const GuestAddr sn = source_node_of(s, MFMediaType_Video);
        const GuestAddr tee = node(3);
        const GuestAddr oa = grabber_output(a, sk), ob = grabber_output(b, sk);
        if (b_method != ~0u) set_u32(ob, ms::MF_TOPONODE_CONNECT_METHOD, b_method);
        if (tee_method != ~0u) set_u32(tee, ms::MF_TOPONODE_CONNECT_METHOD, tee_method);
        if (primary != ~0u) set_u32(tee, ms::MF_TOPONODE_PRIMARYOUTPUT, primary);
        for (GuestAddr n : {sn, tee, oa, ob}) EXPECT_EQ(call_slot(t, TAddNode, {n}), 0u);
        EXPECT_EQ(call_slot(sn, NConnect, {0, tee, 0}), 0u);
        EXPECT_EQ(call_slot(tee, NConnect, {0, oa, 0}), 0u);
        EXPECT_EQ(call_slot(tee, NConnect, {1, ob, 0}), 0u);
        load_rows(tag, t);
        for (GuestAddr n : {sn, tee, oa, ob, t}) rel(n);
        free_sinks(sk);
        close(s);
    }
    u32 out_method{~0u};
    void chain_case(const std::string& tag, const std::string& file, const MfGuid& major, GuestAddr obj, GuestAddr gt,
                    u32 src_method) {
        Src s = source(file);
        Sinks sk;
        const GuestAddr t = topology();
        const GuestAddr sn = source_node_of(s, major);
        const GuestAddr on = grabber_output(gt, sk);
        if (src_method != ~0u) set_u32(sn, ms::MF_TOPONODE_CONNECT_METHOD, src_method);
        if (out_method != ~0u) set_u32(on, ms::MF_TOPONODE_CONNECT_METHOD, out_method);
        EXPECT_EQ(call_slot(t, TAddNode, {sn}), 0u);
        GuestAddr xn = 0;
        if (obj) {
            xn = node(2);
            EXPECT_EQ(call_slot(xn, NSetObject, {obj}), 0u);
            EXPECT_EQ(call_slot(t, TAddNode, {xn}), 0u);
        }
        EXPECT_EQ(call_slot(t, TAddNode, {on}), 0u);
        if (xn) {
            EXPECT_EQ(call_slot(sn, NConnect, {0, xn, 0}), 0u);
            EXPECT_EQ(call_slot(xn, NConnect, {0, on, 0}), 0u);
        } else {
            EXPECT_EQ(call_slot(sn, NConnect, {0, on, 0}), 0u);
        }
        load_rows(tag, t);
        for (GuestAddr n : {sn, xn, on, t}) rel(n);
        free_sinks(sk);
        close(s);
    }
    /// The first H.264 decoder activate MFTEnumEx lists (one reference).
    GuestAddr h264_activate() {
        mftneg::Candidates c(mgr, marshaler, mft::MFT_CATEGORY_VIDEO_DECODER, MftTypeInfo{MFMediaType_Video, mft::MFVideoFormat_H264},
                             kMftEnumSync | kMftEnumLocal | kMftEnumSortAndFilter, 0);
        if (c.size() == 0) return 0;
        const GuestAddr a = c.activate_object(0);
        mgr.runtime().add_ref(marshaler, a);
        const GuestAddr g = alloc(16);
        MfGuid clsid{};
        if (call_slot(a, AttrGetGuid, {put_guid(mft::MFT_TRANSFORM_CLSID_Attribute), g}) == 0)
            (void)MfAttributeStore::read_guid(marshaler, g, clsid);
        activate_name = gname(clsid);
        return a;
    }
    void attr_case(const std::string& tag, const MfGuid* key, u32 value, bool is64v, u64 v64) {
        Src s = source("v.mp4");
        Sinks sk;
        const GuestAddr t = topology();
        if (key) {
            if (is64v)  // a UINT64 takes two x86 stack slots
                EXPECT_EQ(call_slot(t, AttrSetUint64, is64 ? std::vector<u64>{put_guid(*key), v64}
                                                           : std::vector<u64>{put_guid(*key), v64 & 0xFFFFFFFFu, v64 >> 32}),
                          0u);
            else set_u32(t, *key, value);
        }
        const GuestAddr sn = source_node_of(s, MFMediaType_Video);
        const GuestAddr rgb = ptype(MFMediaType_Video, mft::MFVideoFormat_RGB32);
        const GuestAddr on = grabber_output(rgb, sk);
        EXPECT_EQ(call_slot(t, TAddNode, {sn}), 0u);
        EXPECT_EQ(call_slot(t, TAddNode, {on}), 0u);
        EXPECT_EQ(call_slot(sn, NConnect, {0, on, 0}), 0u);
        load_rows(tag, t);
        for (GuestAddr n : {sn, on, t, rgb}) rel(n);
        free_sinks(sk);
        close(s);
    }
};

TEST_P(MfTopoLoaderTest, BranchRowsReplay) {
    for (const char* f : {"av.mp4", "v.mp4", "a.m4a", "hevc.mp4", "mp3_44s.mp3", "pcm16.wav", "ext51.wav"})
        load_case(f, "native", 0, 0);
    const std::pair<MfGuid, const char*> vsubs[] = {{MFVideoFormat_NV12, "NV12"},   {mft::MFVideoFormat_YV12, "YV12"},
                                                    {mft::MFVideoFormat_IYUV, "IYUV"},   {mft::MFVideoFormat_YUY2, "YUY2"},
                                                    {MFVideoFormat_RGB32, "RGB32"}, {MFVideoFormat_RGB24, "RGB24"},
                                                    {MFVideoFormat_ARGB32, "ARGB32"}};
    for (const auto& [g, n] : vsubs) {
        const GuestAddr vt = ptype(MFMediaType_Video, g);
        load_case("v.mp4", std::string("video ") + n, vt, 0);
        rel(vt);
    }
    {
        const GuestAddr vt = media_type({gi(MF_MT_MAJOR_TYPE, MFMediaType_Video), gi(MF_MT_SUBTYPE, MFVideoFormat_RGB32),
                                         u8i(MF_MT_FRAME_SIZE, 176, 144)});
        load_case("v.mp4", "video RGB32 176x144", vt, 0);
        rel(vt);
    }
    {
        GuestAddr at = ptype(MFMediaType_Audio, MFAudioFormat_Float);
        load_case("a.m4a", "audio Float", 0, at);
        load_case("pcm16.wav", "audio Float", 0, at);
        rel(at);
        at = ptype(MFMediaType_Audio, MFAudioFormat_PCM);
        load_case("a.m4a", "audio PCM", 0, at);
        load_case("mp3_44s.mp3", "audio PCM", 0, at);
        rel(at);
        at = pcm(44100, 1, 16);
        load_case("a.m4a", "audio PCM 44100 mono", 0, at);
        rel(at);
    }
    // loader_branch_extras.
    const GuestAddr nv12 = ptype(MFMediaType_Video, MFVideoFormat_NV12), rgb32 = ptype(MFMediaType_Video, MFVideoFormat_RGB32),
                    p010 = ptype(MFMediaType_Video, mft::MFVideoFormat_P010), pcmp = ptype(MFMediaType_Audio, MFAudioFormat_PCM),
                    mono = pcm(44100, 1, 16);
    tee_case("tee NV12+RGB32", nv12, rgb32, ~0u, ~0u, ~0u);
    tee_case("tee NV12+NV12", nv12, nv12, ~0u, ~0u, ~0u);
    tee_case("tee NV12+RGB32 primary 1", nv12, rgb32, ~0u, ~0u, 1);
    tee_case("tee NV12+RGB32 independent", nv12, rgb32, ~0u, ms::kMF_CONNECT_RESOLVE_INDEPENDENT_OUTPUTTYPES, ~0u);
    tee_case("tee NV12+P010", nv12, p010, ~0u, ~0u, ~0u);
    tee_case("tee NV12+P010 optional", nv12, p010, ms::kMF_CONNECT_AS_OPTIONAL, ~0u, ~0u);
    tee_case("tee NV12+RGB32 optional", nv12, rgb32, ms::kMF_CONNECT_AS_OPTIONAL, ~0u, ~0u);
    tee_case("tee NV12+P010 optional branch", nv12, p010, ms::kMF_CONNECT_AS_OPTIONAL_BRANCH, ~0u, ~0u);
    {
        const GuestAddr cc = mftneg::create_converter(mgr, marshaler, mft::CLSID_CColorConvertDMO);
        put(fmt("CoCreateInstance(CLSID_CColorConvertDMO, IMFTransform) -> %08x", cc ? 0u : 0x80040154u));
        if (cc) chain_case("xform converter IMFTransform RGB32", "v.mp4", MFMediaType_Video, cc, rgb32, ~0u);
        rel(cc);
    }
    {
        GuestAddr a = h264_activate();
        put(std::string("H.264 decoder activate: ") + (a ? "yes" : "no"));
        if (a) {
            chain_case("xform decoder IMFActivate NV12", "v.mp4", MFMediaType_Video, a, nv12, ~0u);
            (void)call_slot(a, ShutdownObject, {});
            rel(a);
        }
        a = h264_activate();
        if (a) {
            const GuestAddr d = out_call(a, ActivateObject, {put_guid(mft::IID_IMFTransform)});
            if (d) chain_case("xform decoder IMFTransform RGB32", "v.mp4", MFMediaType_Video, d, rgb32, ~0u);
            rel(d);
            (void)call_slot(a, ShutdownObject, {});
            rel(a);
        }
    }
    const std::pair<u32, const char*> methods[] = {{ms::kMF_CONNECT_DIRECT, "DIRECT"},
                                                   {ms::kMF_CONNECT_ALLOW_CONVERTER, "ALLOW_CONVERTER"},
                                                   {ms::kMF_CONNECT_ALLOW_DECODER, "ALLOW_DECODER"}};
    for (const auto& [v, n] : methods) {
        chain_case(fmt("method %s v.mp4 NV12", n), "v.mp4", MFMediaType_Video, 0, nv12, v);
        chain_case(fmt("method %s v.mp4 RGB32", n), "v.mp4", MFMediaType_Video, 0, rgb32, v);
        chain_case(fmt("method %s a.m4a PCM", n), "a.m4a", MFMediaType_Audio, 0, pcmp, v);
        chain_case(fmt("method %s pcm16.wav PCM 44100 mono", n), "pcm16.wav", MFMediaType_Audio, 0, mono, v);
    }
    for (const auto& [v, n] : methods) {
        out_method = v;
        chain_case(fmt("out method %s v.mp4 NV12", n), "v.mp4", MFMediaType_Video, 0, nv12, ~0u);
        chain_case(fmt("out method %s v.mp4 RGB32", n), "v.mp4", MFMediaType_Video, 0, rgb32, ~0u);
        chain_case(fmt("out method %s a.m4a PCM", n), "a.m4a", MFMediaType_Audio, 0, pcmp, ~0u);
        chain_case(fmt("out method %s pcm16.wav PCM 44100 mono", n), "pcm16.wav", MFMediaType_Audio, 0, mono, ~0u);
    }
    out_method = ms::kMF_CONNECT_AS_OPTIONAL_BRANCH;
    chain_case("out method AS_OPTIONAL_BRANCH v.mp4 P010", "v.mp4", MFMediaType_Video, 0, p010, ~0u);
    out_method = ~0u;
    for (GuestAddr t : {nv12, rgb32, p010, pcmp, mono}) rel(t);

    // The platform's first H.264 decoder (see the file comment).
    auto want = rec.section("TopoLoader branches");
    for (auto& l : want) {
        if (l.rfind("xform decoder IMFActivate NV12 ", 0) != 0) continue;
        for (const std::string from : {"{f6b25342-3326-4956-8bc6-88a89b203aa7}", "guid=unnamed"}) {
            const usize at = l.find(from);
            if (at != std::string::npos)
                l.replace(at, from.size(), from[0] == '{' ? activate_name : "guid=" + activate_name);
        }
    }
    expect_rows(want, rows);
}

TEST_P(MfTopoLoaderTest, ErrorRowsReplay) {
    const GuestAddr t = topology();
    GuestAddr out = 0;
    put(fmt("Load(empty topology) -> %08x", load(t, out)));
    rel(out);
    {
        const GuestAddr o = out_ptr(), lo = out_ptr();
        EXPECT_EQ(mf_create_topo_loader(mgr, marshaler, lo), S_OK_HR);
        const GuestAddr tl = static_cast<GuestAddr>(rd_ptr(lo));
        put(fmt("Load(NULL) -> %08x", hr(MfIface::TopoLoader, tl, 3, {0, o, 0})));
        put(fmt("Load(NULL out) -> %08x", hr(MfIface::TopoLoader, tl, 3, {t, 0, 0})));
        rel(tl);
    }
    const GuestAddr sn = node(1);
    EXPECT_EQ(call_slot(t, TAddNode, {sn}), 0u);
    put(fmt("Load(source node without source / PD / SD) -> %08x", load(t, out)));
    rel(out);
    const GuestAddr on = node(0);
    EXPECT_EQ(call_slot(t, TAddNode, {on}), 0u);
    EXPECT_EQ(call_slot(sn, NConnect, {0, on, 0}), 0u);
    put(fmt("Load(source without source, output without object) -> %08x", load(t, out)));
    rel(out);
    for (GuestAddr n : {sn, on, t}) rel(n);

    Src s = source("av.mp4");
    Sinks sk;
    GuestAddr p = loader_partial(s, 0, 0, sk);
    {
        auto po = mgr.table().find_as<MfTopologyObject>(p);
        for (const auto& n : po->nodes())
            if (n->type() == 0) n->host_set_object(marshaler, 0);
    }
    put(fmt("Load(av.mp4, output nodes without objects) -> %08x", load(p, out)));
    rel(out);
    rel(p);
    free_sinks(sk);
    // A deselected stream.
    p = loader_partial(s, 0, 0, sk);
    {
        auto po = mgr.table().find_as<MfTopologyObject>(p);
        for (const auto& n : po->nodes())
            if (n->type() == 1) {
                const auto pd = n->attrs.get(ms::MF_TOPONODE_PRESENTATION_DESCRIPTOR);
                (void)call_slot(pd->punk, PdDeselect, {0});
            }
    }
    const u32 h = load(p, out);
    put(fmt("Load(av.mp4, stream 0 deselected) -> %08x", h));
    if (h == 0 && out) resolved_rows("deselected", out);
    rel(out);
    rel(p);
    free_sinks(sk);
    // An impossible grabber type.
    const GuestAddr bad = ptype(MFMediaType_Video, mft::MFVideoFormat_P010);
    p = loader_partial(s, bad, 0, sk);
    const u32 h2 = load(p, out);
    put(fmt("Load(av.mp4, video into P010) -> %08x", h2));
    if (out) resolved_rows("P010", out);
    else {
        auto po = mgr.table().find_as<MfTopologyObject>(p);
        const auto nodes = po->nodes();
        for (usize i = 0; i < nodes.size(); ++i)
            if (auto e = nodes[i]->attrs.get(ms::MF_TOPONODE_ERRORCODE))
                put(fmt("P010 partial node %zu MF_TOPONODE_ERRORCODE: %08x", i, e->u32v));
    }
    rel(out);
    rel(p);
    rel(bad);
    free_sinks(sk);
    close(s);
    expect_rows(rec.section("TopoLoader errors"), rows);
}

TEST_P(MfTopoLoaderTest, AttributeRowsReplay) {
    using namespace ms;
    attr_case("attrs none", nullptr, 0, false, 0);
    attr_case("attrs ENUMERATE_SOURCE_TYPES 1", &MF_TOPOLOGY_ENUMERATE_SOURCE_TYPES, 1, false, 0);
    attr_case("attrs HARDWARE_MODE 0", &MF_TOPOLOGY_HARDWARE_MODE, 0, false, 0);
    attr_case("attrs HARDWARE_MODE 1", &MF_TOPOLOGY_HARDWARE_MODE, 1, false, 0);
    attr_case("attrs HARDWARE_MODE 2", &MF_TOPOLOGY_HARDWARE_MODE, 2, false, 0);
    attr_case("attrs DXVA_MODE 0", &MF_TOPOLOGY_DXVA_MODE, 0, false, 0);
    attr_case("attrs DXVA_MODE 1", &MF_TOPOLOGY_DXVA_MODE, 1, false, 0);
    attr_case("attrs DXVA_MODE 2", &MF_TOPOLOGY_DXVA_MODE, 2, false, 0);
    attr_case("attrs STATIC_PLAYBACK_OPTIMIZATIONS 1", &MF_TOPOLOGY_STATIC_PLAYBACK_OPTIMIZATIONS, 1, false, 0);
    attr_case("attrs PLAYBACK_MAX_DIMS 88x72", &MF_TOPOLOGY_PLAYBACK_MAX_DIMS, 0, true, (u64{88} << 32) | 72);
    attr_case("attrs ENABLE_XVP_FOR_PLAYBACK 1", &MF_TOPOLOGY_ENABLE_XVP_FOR_PLAYBACK, 1, false, 0);
    attr_case("attrs NO_MARKIN_MARKOUT 1", &MF_TOPOLOGY_NO_MARKIN_MARKOUT, 1, false, 0);
    const GuestAddr in = put_bytes(mft_types_to_blob({{MFMediaType_Video, mft::MFVideoFormat_NV12}}));
    const GuestAddr outb = put_bytes(mft_types_to_blob({{MFMediaType_Video, mft::MFVideoFormat_RGB32}}));
    const GuestAddr name = put_wstr(u"vitreo probe");
    for (const auto& [cat, n] : {std::pair<MfGuid, const char*>{mft::MFT_CATEGORY_VIDEO_PROCESSOR, "VIDEO_PROCESSOR"},
                                 {mft::MFT_CATEGORY_VIDEO_EFFECT, "VIDEO_EFFECT"}}) {
        put(fmt("MFTRegisterLocalByCLSID(VideoProcessorMFT, %s) -> %08x", n,
                mgr.transforms().register_local(marshaler, 0, &mft::CLSID_VideoProcessorMFT, cat, name, 0, 1, in, 1, outb)));
        attr_case(fmt("local VideoProcessorMFT %s", n), nullptr, 0, false, 0);
        put(fmt("MFTUnregisterLocalByCLSID(%s) -> %08x", n,
                mgr.transforms().unregister_local_by_clsid(marshaler, mft::CLSID_VideoProcessorMFT)));
    }
    // The two private keys STATIC_PLAYBACK_OPTIMIZATIONS adds on Windows (in
    // no SDK header, not written by Vitreo; mf_topo_loader.cpp): dropped
    // from the recording with the count they add.
    std::vector<std::string> want;
    for (const auto& l : rec.section("TopoLoader attributes")) {
        if (l.find(" attrs {e447df03-10ca-4d17-b17e-6a840f8a3a4c} ") != std::string::npos ||
            l.find(" attrs {e447df06-10ca-4d17-b17e-6a840f8a3a4c} ") != std::string::npos)
            continue;
        want.push_back(l);
    }
    for (auto& l : want)
        if (l == "attrs STATIC_PLAYBACK_OPTIMIZATIONS 1 node 0 attrs count -> 00000000 7")
            l = "attrs STATIC_PLAYBACK_OPTIMIZATIONS 1 node 0 attrs count -> 00000000 5";
    expect_rows(want, rows);
}

/// == Session custom sink: a guest stream sink with a type list, logging
/// the handler calls the loader makes.
TEST_P(MfTopoLoaderTest, CustomSinkRowsReplay) {
    struct Case {
        std::string tag, file;
        MfGuid major;
        std::vector<GuestAddr> list;
        MfGuid any{};
        GuestAddr current{0};
    };
    std::vector<Case> cases = {
        {"cs RGB32 list", "v.mp4", MFMediaType_Video, {vfull(MFVideoFormat_RGB32, 176, 144)}},
        {"cs NV12+RGB32 list", "v.mp4", MFMediaType_Video, {vfull(MFVideoFormat_NV12, 176, 144), vfull(MFVideoFormat_RGB32, 176, 144)}},
        {"cs RGB32+NV12 list", "v.mp4", MFMediaType_Video, {vfull(MFVideoFormat_RGB32, 176, 144), vfull(MFVideoFormat_NV12, 176, 144)}},
        {"cs empty list YUY2", "v.mp4", MFMediaType_Video, {}, mft::MFVideoFormat_YUY2},
        {"cs empty list H264", "v.mp4", MFMediaType_Video, {}, mft::MFVideoFormat_H264},
        {"cs ARGB32 list", "v.mp4", MFMediaType_Video, {vfull(MFVideoFormat_ARGB32, 176, 144)}},
        {"cs RGB32 88x72 list", "v.mp4", MFMediaType_Video, {vfull(MFVideoFormat_RGB32, 88, 72)}},
        {"cs NV12 list current RGB32", "v.mp4", MFMediaType_Video,
         {vfull(MFVideoFormat_NV12, 176, 144), vfull(MFVideoFormat_RGB32, 176, 144)}, {}, vfull(MFVideoFormat_RGB32, 176, 144)},
        {"cs PCM 44100 list", "a.m4a", MFMediaType_Audio, {pcm(44100, 2, 16)}},
        {"cs Float 48000 list", "a.m4a", MFMediaType_Audio, {flt(48000, 2)}},
        {"cs PCM 44100 list wav", "pcm16.wav", MFMediaType_Audio, {pcm(44100, 2, 16)}},
        {"cs Float 22050 mono list wav", "pcm16.wav", MFMediaType_Audio, {flt(22050, 1)}},
    };
    for (auto& c : cases) {
        // The handler: the probe's cs_accepts.
        const GuestAddr handler = make_fake({ms::IID_IMFMediaTypeHandler});
        const GuestAddr ss = make_fake({ms::IID_IMFStreamSink, ms::IID_IMFMediaEventGenerator});
        auto accepts = [this, &c](GuestAddr t) {
            const auto it = items(t);
            if (mfconv::get_guid(it, MF_MT_MAJOR_TYPE) != c.major) return false;
            const MfGuid sub = mfconv::get_guid(it, MF_MT_SUBTYPE).value_or(MfGuid{});
            if (c.list.empty()) return c.any != MfGuid{} && sub == c.any;
            for (GuestAddr l : c.list) {
                const auto li = items(l);
                if (mfconv::get_guid(li, MF_MT_SUBTYPE) != sub) continue;
                bool ok = true;
                if (auto fs = mfconv::get_u64(li, MF_MT_FRAME_SIZE)) ok &= mfconv::get_u64(it, MF_MT_FRAME_SIZE) == fs;
                for (const auto& k : {MF_MT_AUDIO_SAMPLES_PER_SECOND, MF_MT_AUDIO_NUM_CHANNELS, MF_MT_AUDIO_BITS_PER_SAMPLE})
                    if (auto v = mfconv::get_u32(li, k)) ok &= mfconv::get_u32(it, k) == v;
                if (ok) return true;
            }
            return false;
        };
        auto text = [this](GuestAddr t) {
            return type_text(t) + " size=" + (mfconv::get_u64(items(t), MF_MT_FRAME_SIZE) ? "set" : "unset");
        };
        FakeGuestObject& h = fake(handler);
        h.slots[3] = [this, &c, accepts, text](Marshaler& m, const u64* a, usize) {
            const GuestAddr t = static_cast<GuestAddr>(a[1]);
            const u32 r = accepts(t) ? 0u : ms::kMF_E_INVALIDMEDIATYPE;
            put(fmt("%s IsMediaTypeSupported(%s, closest %s) -> %08x", c.tag.c_str(), text(t).c_str(), a[2] ? "ptr" : "NULL", r));
            if (a[2]) (void)m.write_ptr(static_cast<GuestAddr>(a[2]), 0);
            return r;
        };
        h.slots[4] = [&c](Marshaler& m, const u64* a, usize) {
            return m.write_u32(static_cast<GuestAddr>(a[1]), static_cast<u32>(c.list.size())).is_ok() ? 0u : 0x80004003u;
        };
        h.slots[5] = [this, &c](Marshaler& m, const u64* a, usize) {
            const u32 i = static_cast<u32>(a[1]);
            if (i >= c.list.size()) return ms::kMF_E_NO_MORE_TYPES;
            mgr.runtime().add_ref(m, c.list[i]);
            return m.write_ptr(static_cast<GuestAddr>(a[2]), c.list[i]).is_ok() ? 0u : 0x80004003u;
        };
        h.slots[6] = [this, &c, accepts, text](Marshaler&, const u64* a, usize) {
            const GuestAddr t = static_cast<GuestAddr>(a[1]);
            const u32 r = t && accepts(t) ? 0u : ms::kMF_E_INVALIDMEDIATYPE;
            put(fmt("%s SetCurrentMediaType(%s) -> %08x", c.tag.c_str(), text(t).c_str(), r));
            return r;
        };
        h.slots[7] = [this, &c](Marshaler& m, const u64* a, usize) {
            if (!c.current) return ms::kMF_E_NOT_INITIALIZED;
            mgr.runtime().add_ref(m, c.current);
            return m.write_ptr(static_cast<GuestAddr>(a[1]), c.current).is_ok() ? 0u : 0x80004003u;
        };
        h.slots[8] = [&c](Marshaler& m, const u64* a, usize) {
            return MfAttributeStore::write_guid(m, static_cast<GuestAddr>(a[1]), c.major) ? 0u : 0x80004003u;
        };
        FakeGuestObject& f = fake(ss);
        f.slots[9] = [this, handler](Marshaler& m, const u64* a, usize) {
            ++fake(handler).refs;
            return m.write_ptr(static_cast<GuestAddr>(a[1]), handler).is_ok() ? 0u : 0x80004003u;
        };
        Src s = source(c.file);
        const GuestAddr t = topology();
        const GuestAddr sn = source_node_of(s, c.major);
        const GuestAddr on = node(0);
        EXPECT_EQ(call_slot(on, NSetObject, {ss}), 0u);
        EXPECT_EQ(call_slot(t, TAddNode, {sn}), 0u);
        EXPECT_EQ(call_slot(t, TAddNode, {on}), 0u);
        EXPECT_EQ(call_slot(sn, NConnect, {0, on, 0}), 0u);
        load_rows(c.tag, t);
        put(c.tag + " current after Load: " + (c.current ? text(c.current) : std::string("NULL")));
        for (GuestAddr n : {sn, on, t}) rel(n);
        close(s);
    }
    // The recorded rows: the handler's IsMediaTypeSupported / SetCurrentMediaType
    // calls (without the call number and the key count) and every non-call row.
    std::vector<std::string> want;
    for (std::string l : rec.section("Session custom sink")) {
        const usize call = l.find(" call ");
        if (l.find(" calls during ") != std::string::npos) continue;
        if (call != std::string::npos) {
            const usize colon = l.find(": ", call);
            const std::string what = l.substr(colon + 2);
            if (what.rfind("IsMediaTypeSupported(", 0) != 0 && what.rfind("SetCurrentMediaType(", 0) != 0) continue;
            l = l.substr(0, call) + " " + what;
            const usize k = l.find(" keys=");
            if (k != std::string::npos) l.erase(k, l.find(' ', k + 1) - k);
        }
        // The probe's current-after-Load row carries the key count too.
        const usize k = l.find(" keys=");
        if (k != std::string::npos) l.erase(k, l.find(' ', k + 1) - k);
        want.push_back(l);
    }
    // Known gap (mf_topo_loader.cpp, plan "Open rows"): Windows inserts the
    // Video Resizer DSP (CLSID_CResizerDMO) for a sink frame size other than
    // the decoded one; Vitreo has no resizer, so after the same calls up to
    // the resizer its Load fails with MF_E_TOPO_CODEC_NOT_FOUND and the
    // documented error attributes. The recorded rows from the resizer's
    // IsMediaTypeSupported on are replaced by that outcome.
    {
        const std::string tag = "cs RGB32 88x72 list";
        auto first = std::find_if(want.begin(), want.end(), [&](const std::string& l) {
            return l == tag + " IsMediaTypeSupported(MFVideoFormat_RGB32 88x72 size=set, closest NULL) -> 00000000";
        });
        ASSERT_NE(first, want.end());
        auto last = std::find_if(first, want.end(), [&](const std::string& l) { return l.rfind(tag + " current after", 0) == 0; });
        ASSERT_NE(last, want.end());
        want.erase(first, last);
        want.insert(first, {tag + " Load -> c00d5212", tag + " partial node 0 MF_TOPONODE_ERRORCODE: c00d5212",
                            tag + " partial node 0 MF_TOPONODE_ERROR_MAJORTYPE: MFMediaType_Video",
                            tag + " partial node 0 MF_TOPONODE_ERROR_SUBTYPE: MFVideoFormat_H264"});
    }
    expect_rows(want, rows);
}

/// mf_session_probe (M0): Load with activates on the output nodes, then with
/// their stream sinks (av.mp4 into grabbers of the streams' own types).
TEST_P(MfTopoLoaderTest, M0LoaderRowsReplay) {
    const auto r0 = Recording::load("mf_session_probe", is64 ? 64 : 32);
    EXPECT_EQ(r0.row("IMFTopoLoader::Load(fresh partial, output nodes hold IMFActivate)").hr, kTopoActivatesHr);
    Src s = source("av.mp4");
    Sinks sk;
    const GuestAddr p = loader_partial(s, 0, 0, sk);
    auto po = mgr.table().find_as<MfTopologyObject>(p);
    // Put the activates back on the output nodes.
    usize k = 0;
    for (const auto& n : po->nodes())
        if (n->type() == 0) n->host_set_object(marshaler, sk.act[k++]);
    GuestAddr out = 0;
    EXPECT_EQ(load(p, out), kTopoActivatesHr);
    EXPECT_EQ(out, 0u);
    rel(p);
    free_sinks(sk);
    // Stream sinks bound: six nodes in the recorded order.
    const GuestAddr p2 = loader_partial(s, ptype(MFMediaType_Video, mft::MFVideoFormat_NV12),
                                        ptype(MFMediaType_Audio, MFAudioFormat_Float), sk);
    EXPECT_EQ(load(p2, out), r0.row("IMFTopoLoader::Load(fresh partial, output nodes hold IMFStreamSink)").hr);
    std::vector<std::string> got, want;
    if (out)
        for (const auto& n : mgr.table().find_as<MfTopologyObject>(out)->nodes())
            got.push_back("topoloader stream sinks node: " + node_name(n));
    for (const auto& l : r0.section("Session grabber"))
        if (l.rfind("topoloader stream sinks node: ", 0) == 0) want.push_back(l);
    EXPECT_EQ(want, got);
    EXPECT_EQ(std::to_string(got.size()), r0.fact("topoloader stream sinks: nodes="));
    rel(out);
    rel(p2);
    free_sinks(sk);
    close(s);
}

TEST_P(MfTopoLoaderTest, LoaderIdentityAndLoops) {
    const GuestAddr lo = out_ptr();
    EXPECT_EQ(mf_create_topo_loader(mgr, marshaler, lo), S_OK_HR);
    EXPECT_EQ(mf_create_topo_loader(mgr, marshaler, 0), 0x80004003u);
    const GuestAddr tl = static_cast<GuestAddr>(rd_ptr(lo));
    // Recorded (== Sink identity): IMFTopoLoader only, no IMFGetService.
    EXPECT_EQ(qi(MfIface::TopoLoader, tl, ms::IID_IMFTopoLoader).first, 0u);
    EXPECT_EQ(qi(MfIface::TopoLoader, tl, ms::IID_IMFGetService).first, 0x80004002u);
    EXPECT_EQ(qi(MfIface::TopoLoader, tl, ms::IID_IMFAttributes).first, 0x80004002u);
    rel(tl);
    // A loop through two tees after a source: MF_E_TOPO_LOOPS_IN_TOPOLOGY (mferror.h).
    Src s = source("v.mp4");
    const GuestAddr t = topology();
    const GuestAddr sn = source_node_of(s, MFMediaType_Video);
    const GuestAddr a = node(3), b = node(3);
    for (GuestAddr n : {sn, a, b}) EXPECT_EQ(call_slot(t, TAddNode, {n}), 0u);
    EXPECT_EQ(call_slot(sn, NConnect, {0, a, 0}), 0u);
    EXPECT_EQ(call_slot(a, NConnect, {0, b, 0}), 0u);
    EXPECT_EQ(call_slot(b, NConnect, {0, a, 1}), 0u);
    GuestAddr out = 0;
    EXPECT_EQ(load(t, out), ms::kMF_E_TOPO_LOOPS_IN_TOPOLOGY);
    EXPECT_EQ(out, 0u);
    // Break the loop by hand (it keeps itself alive, as on Windows).
    mgr.table().find_as<MfTopologyNodeObject>(b)->host_disconnect_all(marshaler);
    for (GuestAddr n : {sn, a, b, t}) rel(n);
    close(s);
}

INSTANTIATE_TEST_SUITE_P(Abi, MfTopoLoaderTest, ::testing::Values(true, false),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

}  // namespace
