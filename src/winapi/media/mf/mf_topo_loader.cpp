// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_topo_loader.cpp
/// @brief The topology loader. Rules, from Learn IMFTopoLoader::Load /
/// "Creating Playback Topologies" and, where Learn is silent, the rows of
/// mf_m6_session_probe{64,32}.expected (sections named with each rule):
///
///  - Validation: NULL input / output E_POINTER ("Load(NULL) -> 80004003");
///    an output node holding an IMFActivate MF_E_TOPO_SINK_ACTIVATES_UNSUPPORTED
///    (mf_session_probe "... output nodes hold IMFActivate -> c00d521b");
///    no source node with a connected output MF_E_TOPO_UNSUPPORTED ("Load(empty
///    topology) -> c00d5214", "(source node without source / PD / SD) ->
///    c00d5214"); a source node missing MF_TOPONODE_SOURCE / _PRESENTATION_
///    DESCRIPTOR / _STREAM_DESCRIPTOR MF_E_ATTRIBUTENOTFOUND ("(source without
///    source, output without object) -> c00d36e6"); MF_CONNECT_AS_OPTIONAL on
///    an output node, and MF_CONNECT_AS_OPTIONAL_BRANCH outside a tee's
///    branch, MF_E_TOPO_UNSUPPORTED ("tee NV12+P010 optional -> c00d5214",
///    "out method AS_OPTIONAL_BRANCH v.mp4 P010 -> c00d5214"); a cycle
///    MF_E_TOPO_LOOPS_IN_TOPOLOGY (mferror.h; not recorded). The stream's
///    selection is not checked ("Load(av.mp4, stream 0 deselected) -> 0").
///  - The result is a new topology with the partial's TOPOID (Learn
///    IMFMediaSession::GetFullTopology finds it by that id), the partial's
///    attributes and MF_TOPOLOGY_RESOLUTION_STATUS 0 ("topology attrs
///    MF_TOPOLOGY_RESOLUTION_STATUS -> u32=0"), copies of the partial's
///    nodes (ids, objects, attributes, pref types) and the transforms the
///    loader inserts; nodes are listed depth first from each source node in
///    the partial's order, each inserted transform right after the node it
///    feeds ("av.mp4 native" / M0 "topoloader stream sinks node: ..."; "tee
///    NV12+RGB32 node 3: ... CMSH264DecoderMFT", "xform converter ... node 2:
///    ... CMSH264DecoderMFT"). pCurrentTopo is never reused ("pCurrentTopo
///    transforms: 1 same object: 0").
///  - Node attributes written: source nodes MF_TOPONODE_MEDIASTART 0;
///    output nodes MF_TOPONODE_STREAMID 0, whatever the stream sink's
///    identifier (== Session custom sink "MF_TOPONODE_STREAMID -> u32=0",
///    GetIdentifier never called); inserted decoders MF_TOPONODE_DECODER 1
///    and MF_TOPONODE_TRANSFORM_OBJECTID; inserted converters the object id
///    only, the video processor (MF_TOPOLOGY_ENABLE_XVP_FOR_PLAYBACK) none
///    ("attrs ENABLE_XVP_FOR_PLAYBACK 1 node 3 attrs count -> 0"); an
///    IMFActivate on a transform node is activated and the node gets its
///    MFT_TRANSFORM_CLSID_Attribute as the object id ("xform decoder
///    IMFActivate NV12 node 1 attrs MF_TOPONODE_TRANSFORM_OBJECTID");
///    MF_TOPONODE_MARKIN_HERE / _MARKOUT_HERE 1 on every decoder (an inserted
///    one, or a transform node given as IMFTransform whose input is
///    compressed) and on every source node not followed directly by an
///    inserted decoder ("v.mp4 video NV12 node 2 attrs MF_TOPONODE_MARKIN_HERE",
///    "tee NV12+RGB32 node 0 / 3 / 5", "xform decoder IMFTransform RGB32 node
///    0 / 1", "pcm16.wav audio Float node 0"); none with
///    MF_TOPOLOGY_NO_MARKIN_MARKOUT.
///  - Types into a stream sink (== Session custom sink, "cs ..." rows; the
///    loader never calls SetCurrentMediaType on the sink, "current after Load:
///    NULL"): (A) the upstream type itself (IsMediaTypeSupported, closest
///    NULL); (B) the sink's targets: its current type when it has one (and
///    IsMediaTypeSupported accepts it), else its type list; (C) a decoder
///    (the first enumerated that takes the type) whose output matches a
///    target (subtype, and frame size / rate / channels / bits where the
///    target has them), in target order; (D) each decoder output in its own
///    order; (E) a converter after the decoder's first output (or after an
///    uncompressed upstream): video CLSID_CColorConvertDMO (the video
///    processor with ENABLE_XVP_FOR_PLAYBACK; a locally registered processor
///    is not used, "local VideoProcessorMFT ... node 3: ... CColorConvertDMO"),
///    audio CLSID_CResamplerMediaObject, its output per target. A target frame
///    size other than the decoded one needs the Video Resizer DSP
///    ("cs RGB32 88x72 list node 4: ... CLSID_CResizerDMO"), which Vitreo
///    does not have: MF_E_TOPO_CODEC_NOT_FOUND with one UNIMPLEMENTED line.
///  - MF_TOPONODE_CONNECT_METHOD is read on the output node only ("method
///    DIRECT v.mp4 RGB32" on the source node inserts the decoder and the
///    converter): DIRECT fails with the sink's answer ("out method DIRECT
///    v.mp4 NV12 -> c00d36b4"); ALLOW_CONVERTER fails a compressed upstream
///    with MF_E_INVALIDMEDIATYPE (video) / MF_E_TRANSFORM_NOT_POSSIBLE_FOR_
///    CURRENT_MEDIATYPE_COMBINATION (audio) ("out method ALLOW_CONVERTER
///    v.mp4 NV12 -> c00d36b4", "a.m4a PCM -> c00d6d6f").
///  - Tees pass the upstream type to every output (their pref types are set
///    to it) and each branch is resolved on its own ("tee NV12+RGB32 node 1
///    output 0 / 1 current type -> MFVideoFormat_H264"); a failing branch
///    into an output node with MF_CONNECT_AS_OPTIONAL_BRANCH is dropped
///    ("tee NV12+P010 optional branch nodes: 4", tee output 1 unconnected).
///  - A failing connection writes MF_TOPONODE_ERRORCODE on the partial's
///    upstream node, with MF_TOPONODE_ERROR_MAJORTYPE / _SUBTYPE of the
///    upstream type for MF_E_TOPO_CODEC_NOT_FOUND ("tee NV12+P010 partial node
///    1 MF_TOPONODE_ERRORCODE: c00d5212", "... ERROR_SUBTYPE: MFVideoFormat_H264";
///    "out method DIRECT ... partial node 0 MF_TOPONODE_ERRORCODE: c00d36b4"
///    alone). HARDWARE_MODE 2 enumerates hardware decoders only ("attrs
///    HARDWARE_MODE 2 Load -> c00d5212").
///  - D3D (design decision 6): every output node's object is asked for
///    MR_VIDEO_ACCELERATION_SERVICE as IMFDXGIDeviceManager, then as
///    IDirect3DDeviceManager9 ("cs ... GetService(MR_VIDEO_ACCELERATION_SERVICE,
///    IID_IMFDXGIDeviceManager)", "... {a0cade0f-...}"); a manager it gives is
///    offered to the video decoders inserted for it (MFT_MESSAGE_SET_D3D_MANAGER)
///    unless MF_TOPOLOGY_DXVA_MODE is MFTOPOLOGY_DXVA_NONE, and only when the
///    decoder is Direct3D aware (Learn "Supporting DXVA 2.0 in Media
///    Foundation": MF_SA_D3D_AWARE on its GetAttributes; recorded == EVR
///    software decoder session: a decoder without it is never sent
///    SET_D3D_MANAGER). The manager's provider is kept on the nodes:
///    {b8aa3129-dfc9-423a-8acd-1d82850a3d1f} on the output node always
///    ("sw session full node 2 attrs {b8aa3129-...} -> 00000000 unknown"),
///    and for a decoder that took the manager MF_TOPONODE_D3DAWARE = 1 plus
///    {b8aa3129-...} on the upstream node and MF_TOPONODE_D3DAWARE = 1 plus
///    {66289bfb-1df1-4951-a97a-d7bd1d03ac76} on the decoder node ("evr
///    session full node 0 / 2 attrs ..."). Undocumented GUIDs, names from the
///    rows only. Unrecorded: a Direct3D-aware transform the application put
///    in the topology itself is not sent the manager.

#include "winapi/media/mf/mf_topo_loader.hpp"

#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mf/mf_topology.hpp"
#include "winapi/media/mf/mf_transform_protocol.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_image_layout.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mf_transform_types.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "winapi/media/mft/mft_type_negotiation.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace vitreo::winapi::inline mf {

namespace {

using namespace mfsession;
using mfsession::IID_IDirect3DDeviceManager9;
using mfsession::IID_IMFDXGIDeviceManager;
using mfsession::IID_IMFGetService;
using mfsession::MR_VIDEO_ACCELERATION_SERVICE;
namespace g = mfguid;
using Item = MfAttributeStore::Item;
using Items = std::vector<Item>;
using NodePtr = std::shared_ptr<MfTopologyNodeObject>;

constexpr u32 S_OK_HR = 0;
constexpr u32 E_FAIL_HR = 0x80004005u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_NOINTERFACE_HR = 0x80004002u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 kTransformNotPossible = 0xC00D6D6Fu;
// CODECAPI_AVDecVideoSWPowerLevel (codecapi.h).
constexpr MfGuid kCodecApiAVDecVideoSWPowerLevel = mf_guid(0xfb5d2347, 0x4dd8, 0x4509, 0xae, 0xd0, 0xdb, 0x5f, 0xa9, 0xaa, 0x93, 0xf4);  // MF_E_TRANSFORM_NOT_POSSIBLE_FOR_CURRENT_MEDIATYPE_COMBINATION

// Slots (mfidl.h / mfobjects.h / mftransform.h).
constexpr u32 kAttrGetUint32 = 7, kAttrGetGuid = 10, kAttrSetUint32 = 21, kAttrSetGuid = 24;
constexpr u32 kMftGetAttributes = 8, kMftGetOutputStreamAttributes = 10;
// The loader's node values for the D3D manager's provider (rows of
// mf_m6_session_probe == EVR session / == EVR software decoder session; not
// in the SDK headers).
constexpr MfGuid kNodeD3DProvider = mf_guid(0xb8aa3129, 0xdfc9, 0x423a, 0x8a, 0xcd, 0x1d, 0x82, 0x85, 0x0a, 0x3d, 0x1f);
constexpr MfGuid kNodeDecoderD3DProvider = mf_guid(0x66289bfb, 0x1df1, 0x4951, 0xa9, 0x7a, 0xd7, 0xbd, 0x1d, 0x03, 0xac, 0x76);
constexpr u32 kNodeSetOutputPref = 44, kNodeSetInputPref = 46, kNodeDisconnectOutput = 41;
constexpr u32 kSdGetMediaTypeHandler = 34;
constexpr u32 kTypeHandlerIsSupported = 3, kTypeHandlerCount = 4, kTypeHandlerByIndex = 5, kTypeHandlerCurrent = 7;
constexpr u32 kStreamSinkGetHandler = 9;
constexpr u32 kGetServiceGetService = 3;
constexpr u32 kMftSetInputType = 15, kMftSetOutputType = 16, kMftProcessMessage = 23;
constexpr u32 kActivateObject = 33;

bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

/// One media type the loader holds (one reference) with its items.
struct Ty {
    GuestAddr cell{0};
    Items it;
};

class Ctx {
public:
    Ctx(MfPlatManager& mgr, Marshaler& m) : mgr(mgr), rt(mgr.runtime()), m(m) {}
    ~Ctx() {
        for (GuestAddr t : held) (void)rt.release(m, t);
        for (GuestAddr c : cells) (void)rt.release(m, c);
        view.release(rt, m);
    }
    Ctx(const Ctx&) = delete;
    Ctx& operator=(const Ctx&) = delete;

    MfPlatManager& mgr;
    MfRuntime& rt;
    Marshaler& m;
    MfTopologyView view;
    std::vector<NodePtr> full;          // per view node
    std::vector<GuestAddr> cells;       // every full node cell (one reference each)
    std::vector<NodePtr> order;         // emission order
    std::vector<bool> dropped;          // view nodes left out (optional branches)
    std::vector<GuestAddr> held;        // types and objects to release at the end
    std::vector<MfTopologyNodeObject*> decoders;     // nodes that get the marks
    std::vector<MfTopologyNodeObject*> unmarked_sources;
    std::vector<i32> path;              // DFS stack (view indices)
    std::vector<MfTopologyNodeObject*> video_sources;
    bool enumerate_types{false}, xvp{false}, no_marks{false}, static_opt{false};
    u32 hw_mode{0}, dxva_mode{0};

    u32 vcall(GuestAddr self, u32 slot, std::initializer_list<u64> rest) {
        std::vector<u64> a{self};
        a.insert(a.end(), rest.begin(), rest.end());
        return rt.call(m, self, slot, a.data(), a.size());
    }
    /// Calls @p slot with @p rest then one out pointer; @p out one reference.
    u32 out_call(GuestAddr self, u32 slot, std::initializer_list<u64> rest, GuestAddr& out) {
        out = 0;
        const GuestAddr p = rt.task_alloc(8);
        if (p == 0) return E_OUTOFMEMORY_HR;
        (void)m.write_ptr(p, 0);
        std::vector<u64> a{self};
        a.insert(a.end(), rest.begin(), rest.end());
        a.push_back(p);
        const u32 hr = rt.call(m, self, slot, a.data(), a.size());
        out = static_cast<GuestAddr>(m.read_ptr(p).value_or(0));
        rt.task_free(p);
        if (failed(hr) && out) {
            (void)rt.release(m, out);
            out = 0;
        }
        return hr;
    }
    /// QueryInterface (one reference in the result, 0 on failure).
    GuestAddr qi(GuestAddr punk, const MfGuid& iid, u32* hr_out = nullptr) {
        if (punk == 0) return 0;
        const GuestAddr riid = rt.task_alloc(24);
        if (riid == 0) return 0;
        (void)MfAttributeStore::write_guid(m, riid, iid);
        (void)m.write_ptr(riid + 16, 0);
        const u32 hr = rt.query(m, punk, riid, riid + 16);
        GuestAddr got = static_cast<GuestAddr>(m.read_ptr(riid + 16).value_or(0));
        rt.task_free(riid);
        if (hr_out) *hr_out = hr;
        if (failed(hr)) {
            if (got) (void)rt.release(m, got);
            return 0;
        }
        return got;
    }
    GuestAddr guid_arg(const MfGuid& g, u32 slots = 1) {
        const GuestAddr p = rt.task_alloc(16 * slots);
        if (p) (void)MfAttributeStore::write_guid(m, p, g);
        scratch.push_back(p);
        return p;
    }
    void free_scratch() {
        for (GuestAddr p : scratch) rt.task_free(p);
        scratch.clear();
    }
    Ty hold(GuestAddr cell) {
        Ty t;
        t.cell = cell;
        if (cell) {
            held.push_back(cell);
            u32 hr = 0;
            if (auto it = MfAttributeStore::read_any(rt, m, cell, hr)) t.it = *it;
        }
        return t;
    }
    Ty new_type(const Items& items) {
        auto t = std::make_shared<MfMediaTypeObject>(rt);
        t->attrs.assign(m, items);
        return hold(rt.table.create(m, t, MfIface::MediaType));
    }
    NodePtr new_node(MfNodeType type) {
        MfSessionState& st = mgr.session_state();
        const u32 pid = rt.services.process_id ? rt.services.process_id() : 0u;
        const u64 id = (static_cast<u64>(pid) << 32) | st.next_node_id.fetch_add(1);
        auto n = std::make_shared<MfTopologyNodeObject>(rt, st, static_cast<u32>(type), id);
        const GuestAddr cell = rt.table.create(m, n, MfIface::TopologyNode);
        if (cell == 0) return nullptr;
        cells.push_back(cell);
        return n;
    }
    GuestAddr cell_of(const NodePtr& n) const { return rt.table.primary_cell(*n); }

private:
    std::vector<GuestAddr> scratch;
};

std::optional<MfGuid> guid_of(const Items& it, const MfGuid& k) { return mfconv::get_guid(it, k); }
std::optional<u32> u32_of(const Items& it, const MfGuid& k) { return mfconv::get_u32(it, k); }
const Item* view_attr(const MfNodeView& v, const MfGuid& k) {
    for (const auto& a : v.attributes)
        if (a.key == k) return &a;
    return nullptr;
}

bool is_video(const Ty& t) { return guid_of(t.it, g::MF_MT_MAJOR_TYPE) == g::MFMediaType_Video; }
/// Compressed: audio other than PCM / Float; video whose subtype is not an
/// uncompressed FOURCC / D3DFORMAT MFCalculateImageSize knows.
bool is_compressed(const Ty& t) {
    const MfGuid sub = guid_of(t.it, g::MF_MT_SUBTYPE).value_or(MfGuid{});
    if (!is_video(t)) return !mftneg::is_uncompressed_audio(sub);
    u32 size = 0;
    return mf_calculate_image_size(true, sub.data1, 16, 16, &size) != 0;
}
/// A decoder / transform output matching a sink target: the subtype, and
/// each of frame size, rate, channels and bits the target has.
bool matches(const Ty& o, const Ty& target) {
    if (guid_of(o.it, g::MF_MT_SUBTYPE) != guid_of(target.it, g::MF_MT_SUBTYPE)) return false;
    if (auto fs = mfconv::get_u64(target.it, g::MF_MT_FRAME_SIZE))
        if (mfconv::get_u64(o.it, g::MF_MT_FRAME_SIZE) != fs) return false;
    for (const auto& k : {g::MF_MT_AUDIO_SAMPLES_PER_SECOND, g::MF_MT_AUDIO_NUM_CHANNELS, g::MF_MT_AUDIO_BITS_PER_SAMPLE})
        if (auto v = u32_of(target.it, k))
            if (u32_of(o.it, k) != v) return false;
    return true;
}

/// The stream sink end of a connection: its handler and its D3D manager.
struct SinkEnd {
    GuestAddr handler{0};  // held
    GuestAddr manager{0};  // held, 0 when none
};

/// One connection being resolved: the upstream full node / port, the
/// partial node errors are written on, and the upstream's candidate types.
struct Up {
    NodePtr node;
    u32 port{0};
    i32 view_index{-1};
    bool fixed{true};          // a source / tee type; else a transform's outputs
    GuestAddr transform{0};    // the upstream IMFTransform when !fixed (held)
    std::vector<Ty> types;
};

class Resolver {
public:
    explicit Resolver(Ctx& c) : c(c) {}

    u32 run(GuestAddr& out_topology);

private:
    Ctx& c;

    void set_error(i32 vi, u32 hr, const Ty* type) {
        if (vi < 0) return;
        const GuestAddr cell = c.view.nodes[static_cast<usize>(vi)].cell;
        (void)c.vcall(cell, kAttrSetUint32, {c.guid_arg(MF_TOPONODE_ERRORCODE), hr});
        if (hr == kMF_E_TOPO_CODEC_NOT_FOUND && type) {
            if (auto mj = guid_of(type->it, g::MF_MT_MAJOR_TYPE))
                (void)c.vcall(cell, kAttrSetGuid, {c.guid_arg(MF_TOPONODE_ERROR_MAJORTYPE), c.guid_arg(*mj)});
            if (auto st = guid_of(type->it, g::MF_MT_SUBTYPE))
                (void)c.vcall(cell, kAttrSetGuid, {c.guid_arg(MF_TOPONODE_ERROR_SUBTYPE), c.guid_arg(*st)});
        }
        c.free_scratch();
    }
    void emit(const NodePtr& n) {
        if (std::find(c.order.begin(), c.order.end(), n) == c.order.end()) c.order.push_back(n);
    }
    /// The transform node over @p mft (one reference adopted by the node).
    NodePtr insert_transform(GuestAddr mft, const std::optional<MfGuid>& object_id, bool decoder) {
        NodePtr n = c.new_node(MfNodeType::Transform);
        if (!n) return nullptr;
        n->host_set_object(c.m, mft);
        if (decoder) n->attrs.set_u32(c.m, MF_TOPONODE_DECODER, 1);
        if (object_id) n->attrs.set_guid(c.m, MF_TOPONODE_TRANSFORM_OBJECTID, *object_id);
        if (decoder) c.decoders.push_back(n.get());
        return n;
    }
    /// Links up -> chain... -> down(port) in the full topology.
    void link(const Up& up, const std::vector<NodePtr>& chain, const NodePtr& down, u32 port) {
        NodePtr prev = up.node;
        u32 prev_port = up.port;
        for (const auto& n : chain) {
            emit(n);  // inserted transforms follow the node they feed
            (void)prev->host_connect(c.m, prev_port, n, 0);
            prev = n;
            prev_port = 0;
        }
        (void)prev->host_connect(c.m, prev_port, down, port);
    }
    std::optional<MfGuid> activate_clsid(GuestAddr activate) {
        const GuestAddr out = c.rt.task_alloc(16);
        if (out == 0) return std::nullopt;
        const u32 hr = c.vcall(activate, kAttrGetGuid, {c.guid_arg(mft::MFT_TRANSFORM_CLSID_Attribute), out});
        MfGuid gid{};
        const bool ok = !failed(hr) && MfAttributeStore::read_guid(c.m, out, gid);
        c.rt.task_free(out);
        c.free_scratch();
        return ok ? std::optional<MfGuid>(gid) : std::nullopt;
    }
    std::vector<Ty> outputs_of(GuestAddr mft) {
        std::vector<Ty> v;
        auto outs = mftneg::available_outputs(c.rt, c.m, mft);
        for (auto& [cell, items] : outs) {
            c.held.push_back(cell);
            v.push_back(Ty{cell, std::move(items)});
        }
        return v;
    }
    u32 set_type(GuestAddr mft, bool output, const Ty& t) {
        return c.vcall(mft, output ? kMftSetOutputType : kMftSetInputType, {0, t.cell, 0});
    }

    /// A decoder for @p t (one reference) and its CLSID: the first
    /// enumerated one that takes @p t as input.
    /// MF_SA_D3D_AWARE (nonzero) on @p mft's IMFTransform::GetAttributes store.
    bool d3d_aware(GuestAddr mft) {
        GuestAddr at = 0;
        if (failed(c.out_call(mft, kMftGetAttributes, {}, at)) || !at) return false;
        const GuestAddr v = c.rt.task_alloc(4);
        bool aware = false;
        if (v) {
            (void)c.m.write_u32(v, 0);
            aware = !failed(c.vcall(at, kAttrGetUint32, {c.guid_arg(mft::MF_SA_D3D_AWARE), v})) && c.m.read_u32(v).value_or(0) != 0;
            c.rt.task_free(v);
        }
        c.free_scratch();
        (void)c.rt.release(c.m, at);
        return aware;
    }
    /// Stores @p provider under @p key on @p n (AddRef'd by the store).
    void set_provider(const NodePtr& n, const MfGuid& key, GuestAddr provider) {
        Item it;
        it.key = key;
        it.vt = kVtUnknown;
        it.punk = provider;
        n->attrs.set(c.m, it);
    }

    /// @p d3d: the decoder took @p manager (MFT_MESSAGE_SET_D3D_MANAGER S_OK).
    GuestAddr find_decoder(const Ty& t, GuestAddr manager, std::optional<MfGuid>& clsid, bool& d3d) {
        d3d = false;
        const bool video = is_video(t);
        const MfGuid cat = video ? mft::MFT_CATEGORY_VIDEO_DECODER : mft::MFT_CATEGORY_AUDIO_DECODER;
        // MF_TOPOLOGY_HARDWARE_MODE (Learn): SOFTWARE_ONLY synchronous software
        // MFTs, USE_HARDWARE also hardware ones, USE_ONLY_HARDWARE hardware only.
        u32 flags = kMftEnumLocal | kMftEnumSortAndFilter;
        if (c.hw_mode == kMFTOPOLOGY_HWMODE_USE_ONLY_HARDWARE) flags |= kMftEnumHardware | kMftEnumAsync;
        else if (c.hw_mode == kMFTOPOLOGY_HWMODE_USE_HARDWARE) flags |= kMftEnumSync | kMftEnumAsync | kMftEnumHardware;
        else flags |= kMftEnumSync;
        const MftTypeInfo in{guid_of(t.it, g::MF_MT_MAJOR_TYPE).value_or(MfGuid{}), guid_of(t.it, g::MF_MT_SUBTYPE).value_or(MfGuid{})};
        mftneg::Candidates cand(c.mgr, c.m, cat, in, flags, 0);
        for (usize i = 0; i < cand.size(); ++i) {
            const GuestAddr d = cand.activate(i);
            if (!d) continue;
            if (video && manager && c.dxva_mode != kMFTOPOLOGY_DXVA_NONE && d3d_aware(d))
                d3d = !failed(c.vcall(d, kMftProcessMessage, {kMftMessageSetD3DManager, manager}));
            if (failed(set_type(d, false, t))) {
                (void)c.rt.release(c.m, d);
                continue;
            }
            clsid = activate_clsid(cand.activate_object(i));
            return d;
        }
        return 0;
    }

    u32 sink_supports(const SinkEnd& s, const Ty& t) { return c.vcall(s.handler, kTypeHandlerIsSupported, {t.cell, 0}); }
    std::vector<Ty> sink_targets(const SinkEnd& s) {
        GuestAddr cur = 0;
        if (!failed(c.out_call(s.handler, kTypeHandlerCurrent, {}, cur)) && cur) {
            Ty t = c.hold(cur);
            if (failed(sink_supports(s, t))) return {};
            return {t};
        }
        std::vector<Ty> v;
        for (u32 i = 0; i < 4096; ++i) {
            GuestAddr t = 0;
            if (failed(c.out_call(s.handler, kTypeHandlerByIndex, {i}, t)) || !t) break;
            v.push_back(c.hold(t));
        }
        return v;
    }

    /// A converter from @p from to one of @p targets the sink accepts.
    u32 add_converter(const SinkEnd& s, const Ty& from, const std::vector<Ty>& targets, std::vector<NodePtr>& chain) {
        const bool video = is_video(from);
        const MfGuid clsid = video ? (c.xvp ? mft::CLSID_VideoProcessorMFT : mft::CLSID_CColorConvertDMO)
                                   : mft::CLSID_CResamplerMediaObject;
        for (const Ty& t : targets) {
            const GuestAddr conv = mftneg::create_converter(c.mgr, c.m, clsid);
            if (!conv) return kMF_E_TOPO_CODEC_NOT_FOUND;
            if (failed(set_type(conv, false, from))) {
                (void)c.rt.release(c.m, conv);
                return kMF_E_TOPO_CODEC_NOT_FOUND;
            }
            Ty out;
            if (video) {
                const auto want = mfconv::get_u64(t.it, g::MF_MT_FRAME_SIZE);
                const auto have = mfconv::get_u64(from.it, g::MF_MT_FRAME_SIZE);
                if (want && have && *want != *have) {
                    static std::atomic<bool> once{false};
                    if (!once.exchange(true))
                        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mf!IMFTopoLoader::Load: a sink frame size other "
                                             "than the decoded one needs the Video Resizer DSP (CLSID_CResizerDMO)\n");
                    (void)c.rt.release(c.m, conv);
                    continue;
                }
                for (Ty& o : outputs_of(conv)) {
                    if (guid_of(o.it, g::MF_MT_SUBTYPE) != guid_of(t.it, g::MF_MT_SUBTYPE)) continue;
                    Items full = o.it;
                    for (const auto& k : {g::MF_MT_FRAME_SIZE, g::MF_MT_FRAME_RATE, g::MF_MT_PIXEL_ASPECT_RATIO})
                        if (!mfconv::find(full, k))
                            if (const Item* x = mfconv::find(from.it, k)) full.push_back(*x);
                    mftneg::complete_video(full);
                    out = c.new_type(full);
                    break;
                }
            } else {
                out = c.new_type(mftneg::complete_audio(t.it, from.it));
            }
            if (!out.cell || failed(sink_supports(s, out)) || failed(set_type(conv, true, out))) {
                (void)c.rt.release(c.m, conv);
                continue;
            }
            const bool named = !(video && c.xvp);
            NodePtr n = insert_transform(conv, named ? std::optional<MfGuid>(clsid) : std::nullopt, false);
            (void)c.rt.release(c.m, conv);  // the node holds it
            if (!n) return E_OUTOFMEMORY_HR;
            chain.push_back(n);
            return S_OK_HR;
        }
        return kMF_E_TOPO_CODEC_NOT_FOUND;
    }

    /// Up -> an output node (view index @p di).
    u32 into_sink(Up& up, i32 di, const NodePtr& down) {
        const MfNodeView& dv = c.view.nodes[static_cast<usize>(di)];
        if (dv.object == 0) {  // recorded "Load(av.mp4, output nodes without objects) -> 00000000"
            link(up, {}, down, 0);
            return S_OK_HR;
        }
        SinkEnd s;
        // D3D: MR_VIDEO_ACCELERATION_SERVICE as IMFDXGIDeviceManager, then as
        // IDirect3DDeviceManager9 (recorded call order).
        if (GuestAddr gs = c.qi(dv.object, IID_IMFGetService)) {
            for (const MfGuid& iid : {IID_IMFDXGIDeviceManager, IID_IDirect3DDeviceManager9}) {
                GuestAddr mgr = 0;
                const GuestAddr svc = c.guid_arg(MR_VIDEO_ACCELERATION_SERVICE), riid = c.guid_arg(iid);
                if (!failed(c.out_call(gs, kGetServiceGetService, {svc, riid}, mgr)) && mgr) {
                    s.manager = mgr;
                    c.held.push_back(mgr);
                    break;
                }
            }
            c.free_scratch();
            (void)c.rt.release(c.m, gs);
        }
        if (s.manager) set_provider(down, kNodeD3DProvider, s.manager);
        const GuestAddr ss = c.qi(dv.object, IID_IMFStreamSink);
        if (!ss) return E_NOINTERFACE_HR;
        c.held.push_back(ss);
        s.handler = c.qi(ss, IID_IMFMediaTypeHandler);
        if (!s.handler && failed(c.out_call(ss, kStreamSinkGetHandler, {}, s.handler))) return E_NOINTERFACE_HR;
        if (!s.handler) return E_NOINTERFACE_HR;
        c.held.push_back(s.handler);

        const Item* mi = view_attr(dv, MF_TOPONODE_CONNECT_METHOD);
        const u32 method = mi && mi->vt == kVtUi4 ? mi->u32v : kMF_CONNECT_ALLOW_DECODER;
        const bool allow_conv = (method & kMF_CONNECT_ALLOW_CONVERTER) != 0;
        const bool allow_dec = (method & kMF_CONNECT_ALLOW_DECODER) == kMF_CONNECT_ALLOW_DECODER;

        u32 last = kMF_E_INVALIDMEDIATYPE;
        // (A) the upstream type itself.
        if (up.fixed) {
            for (const Ty& t : up.types) {
                last = sink_supports(s, t);
                if (!failed(last)) {
                    link(up, {}, down, 0);
                    return S_OK_HR;
                }
            }
        }
        // (B) the sink's targets.
        const std::vector<Ty> targets = sink_targets(s);
        const Ty* first = up.types.empty() ? nullptr : &up.types[0];
        // A sink with no current type and no list is asked for the upstream
        // type once more (recorded "cs empty list YUY2 call 35:
        // IsMediaTypeSupported(MFVideoFormat_H264 ...)" after "GetMediaTypeByIndex(0)
        // -> c00d36b9"); "cs empty list H264" connected at the first ask.
        if (targets.empty() && up.fixed && first && !failed(last = sink_supports(s, *first))) {
            link(up, {}, down, 0);
            return S_OK_HR;
        }
        if (method == kMF_CONNECT_DIRECT || (method & 0x7u) == 0) {
            if (!up.fixed)
                for (const Ty& o : up.types)
                    if (!failed(last = sink_supports(s, o)) && !failed(set_type(up.transform, true, o))) {
                        link(up, {}, down, 0);
                        return S_OK_HR;
                    }
            return last;
        }
        std::vector<NodePtr> chain;
        GuestAddr producer = up.fixed ? 0 : up.transform;
        std::vector<Ty> outs = up.fixed ? std::vector<Ty>{} : up.types;
        if (up.fixed && first && is_compressed(*first)) {
            if (!allow_dec) return is_video(*first) ? kMF_E_INVALIDMEDIATYPE : kTransformNotPossible;
            std::optional<MfGuid> clsid;
            bool d3d = false;
            const GuestAddr dec = find_decoder(*first, s.manager, clsid, d3d);
            if (!dec) return kMF_E_TOPO_CODEC_NOT_FOUND;
            NodePtr dn = insert_transform(dec, clsid, true);
            (void)c.rt.release(c.m, dec);
            if (!dn) return E_OUTOFMEMORY_HR;
            if (d3d) {
                up.node->attrs.set_u32(c.m, MF_TOPONODE_D3DAWARE, 1);
                set_provider(up.node, kNodeD3DProvider, s.manager);
                dn->attrs.set_u32(c.m, MF_TOPONODE_D3DAWARE, 1);
                set_provider(dn, kNodeDecoderD3DProvider, s.manager);
            }
            chain.push_back(dn);
            producer = dec;
            outs = outputs_of(dec);
        }
        if (producer) {
            // (C) a producer output matching a target, in target order.
            for (const Ty& t : targets)
                for (const Ty& o : outs)
                    if (matches(o, t) && !failed(sink_supports(s, o)) && !failed(set_type(producer, true, o))) {
                        link(up, chain, down, 0);
                        return S_OK_HR;
                    }
            // (D) each producer output in its own order.
            for (const Ty& o : outs)
                if (!failed(sink_supports(s, o)) && !failed(set_type(producer, true, o))) {
                    link(up, chain, down, 0);
                    return S_OK_HR;
                }
        }
        // (E) a converter.
        if (!allow_conv) return kMF_E_INVALIDMEDIATYPE;
        const Ty* from = producer ? (outs.empty() ? nullptr : &outs[0]) : first;
        if (!from) return kMF_E_TOPO_CODEC_NOT_FOUND;
        if (producer && failed(set_type(producer, true, *from))) return kMF_E_TOPO_CODEC_NOT_FOUND;
        const u32 hr = add_converter(s, *from, targets, chain);
        if (failed(hr)) return hr;
        link(up, chain, down, 0);
        return S_OK_HR;
    }

    /// Up -> a transform node (its object set on @p down).
    u32 into_transform(Up& up, i32 di, const NodePtr& down, GuestAddr& mft) {
        const MfNodeView& dv = c.view.nodes[static_cast<usize>(di)];
        mft = 0;
        bool given_mft = false;
        if (GuestAddr t = c.qi(dv.object, mft::IID_IMFTransform)) {
            mft = t;
            given_mft = true;
        } else if (GuestAddr a = c.qi(dv.object, mft::IID_IMFActivate)) {
            GuestAddr t2 = 0;
            const u32 hr = c.out_call(a, kActivateObject, {c.guid_arg(mft::IID_IMFTransform)}, t2);
            c.free_scratch();
            if (failed(hr) || !t2) {
                (void)c.rt.release(c.m, a);
                return failed(hr) ? hr : E_FAIL_HR;
            }
            down->host_set_object(c.m, t2);
            if (auto id = activate_clsid(a)) down->attrs.set_guid(c.m, MF_TOPONODE_TRANSFORM_OBJECTID, *id);
            (void)c.rt.release(c.m, a);
            mft = t2;
        } else {
            // No transform on the node: Learn requires an IMFTransform or an
            // IMFActivate for one (not recorded).
            return kMF_E_TOPO_UNSUPPORTED;
        }
        c.held.push_back(mft);
        if (given_mft) {
            // An application's transform (mf_transform_protocol.hpp, recorded
            // "sw session resolve call: QI {0000010c-...} no, ... GetAttributes,
            // SetInputType, GetOutputStreamAttributes(0), SetOutputType").
            // IPersist answered: its class id names the node (recorded "swa
            // session full node 1: MF_TOPOLOGY_TRANSFORM_NODE {probe clsid}",
            // "attrs MF_TOPONODE_TRANSFORM_OBJECTID"). An MF_SA_D3D_AWARE
            // application transform gets no MFT_MESSAGE_SET_D3D_MANAGER
            // (recorded == EVR D3D aware decoder session: its calls are those
            // of one that is not aware).
            if (auto id = mftproto::persist_class_id(c.rt, c.m, dv.object))
                down->attrs.set_guid(c.m, MF_TOPONODE_TRANSFORM_OBJECTID, *id);
            // The recorded GetAttributes before SetInputType (the loader
            // reads the awareness; it sends nothing for it).
            (void)d3d_aware(mft);
        }
        auto output_attrs = [&] {
            if (!given_mft) return;
            GuestAddr oa = 0;
            if (!failed(c.out_call(mft, kMftGetOutputStreamAttributes, {0}, oa)) && oa) (void)c.rt.release(c.m, oa);
        };
        if (up.fixed) {
            for (const Ty& t : up.types)
                if (!failed(set_type(mft, false, t))) {
                    output_attrs();
                    if (given_mft && is_compressed(t)) c.decoders.push_back(down.get());
                    link(up, {}, down, 0);
                    return S_OK_HR;
                }
            const Ty* first = up.types.empty() ? nullptr : &up.types[0];
            if (!first || !is_compressed(*first)) return kMF_E_TOPO_CODEC_NOT_FOUND;
            std::optional<MfGuid> clsid;
            bool d3d = false;
            const GuestAddr dec = find_decoder(*first, 0, clsid, d3d);
            if (!dec) return kMF_E_TOPO_CODEC_NOT_FOUND;
            NodePtr dn = insert_transform(dec, clsid, true);
            (void)c.rt.release(c.m, dec);
            if (!dn) return E_OUTOFMEMORY_HR;
            for (const Ty& o : outputs_of(dec))
                if (!failed(set_type(mft, false, o)) && !failed(set_type(dec, true, o))) {
                    link(up, {dn}, down, 0);
                    return S_OK_HR;
                }
            return kMF_E_TOPO_CODEC_NOT_FOUND;
        }
        for (const Ty& o : up.types)
            if (!failed(set_type(mft, false, o)) && !failed(set_type(up.transform, true, o))) {
                output_attrs();
                link(up, {}, down, 0);
                return S_OK_HR;
            }
        return kMF_E_TOPO_CODEC_NOT_FOUND;
    }

    /// Resolves every output of view node @p vi (full node @p n) given its
    /// candidate types (@p up carries them), depth first.
    u32 walk(i32 vi, Up proto) {
        const MfNodeView& v = c.view.nodes[static_cast<usize>(vi)];
        if (std::find(c.path.begin(), c.path.end(), vi) != c.path.end()) return kMF_E_TOPO_LOOPS_IN_TOPOLOGY;
        c.path.push_back(vi);
        for (u32 k = 0; k < v.outputs.size(); ++k) {
            const i32 di = v.outputs[k].node;
            if (di < 0) continue;
            if (std::find(c.path.begin(), c.path.end(), di) != c.path.end()) return kMF_E_TOPO_LOOPS_IN_TOPOLOGY;
            const MfNodeView& dv = c.view.nodes[static_cast<usize>(di)];
            const NodePtr& down = c.full[static_cast<usize>(di)];
            Up up = proto;
            up.port = k;
            up.view_index = vi;
            const usize mark = c.order.size();
            emit(down);
            u32 hr = S_OK_HR;
            GuestAddr next_mft = 0;
            switch (static_cast<MfNodeType>(dv.type)) {
                case MfNodeType::Output: hr = into_sink(up, di, down); break;
                case MfNodeType::Transform: hr = into_transform(up, di, down, next_mft); break;
                case MfNodeType::Tee: {
                    // The tee passes the upstream type on (its pref types).
                    if (up.types.empty()) {
                        hr = kMF_E_TOPO_CODEC_NOT_FOUND;
                        break;
                    }
                    const Ty& t = up.types[0];
                    if (!up.fixed && failed(set_type(up.transform, true, t))) {
                        hr = kMF_E_TOPO_CODEC_NOT_FOUND;
                        break;
                    }
                    link(up, {}, down, 0);
                    const GuestAddr dc = c.cell_of(down);
                    (void)c.vcall(dc, kNodeSetInputPref, {0, t.cell});
                    for (u32 o = 0; o < dv.outputs.size(); ++o) (void)c.vcall(dc, kNodeSetOutputPref, {o, t.cell});
                    break;
                }
                case MfNodeType::SourceStream: hr = kMF_E_TOPO_UNSUPPORTED; break;  // a source has no input
            }
            if (failed(hr)) {
                const bool tee_up = static_cast<MfNodeType>(v.type) == MfNodeType::Tee;
                const Item* mi = view_attr(dv, MF_TOPONODE_CONNECT_METHOD);
                const bool optional = mi && mi->vt == kVtUi4 && (mi->u32v & kMF_CONNECT_AS_OPTIONAL_BRANCH);
                if (tee_up && optional && static_cast<MfNodeType>(dv.type) == MfNodeType::Output) {
                    // Recorded "tee NV12+P010 optional branch": the branch is dropped.
                    c.order.resize(mark);
                    (void)c.vcall(c.cell_of(proto.node), kNodeDisconnectOutput, {k});
                    c.dropped[static_cast<usize>(di)] = true;
                    continue;
                }
                set_error(vi, hr, up.types.empty() ? nullptr : &up.types[0]);
                return hr;
            }
            // Continue below a transform / tee.
            if (static_cast<MfNodeType>(dv.type) == MfNodeType::Transform) {
                Up next;
                next.node = down;
                next.fixed = false;
                next.transform = next_mft;
                next.types = outputs_of(next_mft);
                hr = walk(di, next);
            } else if (static_cast<MfNodeType>(dv.type) == MfNodeType::Tee) {
                Up next;
                next.node = down;
                next.fixed = true;
                next.types = {up.types[0]};
                hr = walk(di, next);
            }
            if (failed(hr)) return hr;
        }
        c.path.pop_back();
        return S_OK_HR;
    }

    u32 source_types(const MfNodeView& v, std::vector<Ty>& out) {
        if (!view_attr(v, MF_TOPONODE_SOURCE) || !view_attr(v, MF_TOPONODE_PRESENTATION_DESCRIPTOR))
            return kMF_E_ATTRIBUTENOTFOUND;
        const Item* sdi = view_attr(v, MF_TOPONODE_STREAM_DESCRIPTOR);
        if (!sdi) return kMF_E_ATTRIBUTENOTFOUND;
        if (sdi->vt != kVtUnknown) return kMF_E_INVALIDTYPE;
        u32 hr = 0;
        const GuestAddr sd = c.qi(sdi->punk, IID_IMFStreamDescriptor, &hr);
        if (!sd) return hr;
        c.held.push_back(sd);
        GuestAddr h = 0;
        hr = c.out_call(sd, kSdGetMediaTypeHandler, {}, h);
        if (failed(hr)) return hr;
        c.held.push_back(h);
        GuestAddr cur = 0;
        if (!c.enumerate_types && !failed(c.out_call(h, kTypeHandlerCurrent, {}, cur)) && cur) {
            out.push_back(c.hold(cur));
            return S_OK_HR;
        }
        // No current type (recorded "pcm16.wav native node 0 output 0 current
        // type -> c00d36b6"): the handler's types, the first one only unless
        // MF_TOPOLOGY_ENUMERATE_SOURCE_TYPES.
        const GuestAddr cnt = c.rt.task_alloc(4);
        u32 n = 0;
        if (cnt && !failed(c.vcall(h, kTypeHandlerCount, {cnt}))) n = m_read_u32(cnt);
        c.rt.task_free(cnt);
        for (u32 i = 0; i < n; ++i) {
            GuestAddr t = 0;
            if (failed(c.out_call(h, kTypeHandlerByIndex, {i}, t)) || !t) break;
            out.push_back(c.hold(t));
            if (!c.enumerate_types) break;
        }
        return out.empty() ? kMF_E_TOPO_CODEC_NOT_FOUND : S_OK_HR;
    }
    u32 m_read_u32(GuestAddr p) { return c.m.read_u32(p).value_or(0); }
};

u32 Resolver::run(GuestAddr& out_topology) {
    MfRuntime& rt = c.rt;
    Marshaler& m = c.m;
    const auto& nodes = c.view.nodes;
    const auto topo_u32 = [&](const MfGuid& k) -> u32 {
        for (const auto& a : c.view.attributes)
            if (a.key == k && a.vt == kVtUi4) return a.u32v;
        return 0;
    };
    c.enumerate_types = topo_u32(MF_TOPOLOGY_ENUMERATE_SOURCE_TYPES) != 0;
    c.xvp = topo_u32(MF_TOPOLOGY_ENABLE_XVP_FOR_PLAYBACK) != 0;
    c.no_marks = topo_u32(MF_TOPOLOGY_NO_MARKIN_MARKOUT) != 0;
    c.static_opt = topo_u32(MF_TOPOLOGY_STATIC_PLAYBACK_OPTIMIZATIONS) != 0;
    c.hw_mode = topo_u32(MF_TOPOLOGY_HARDWARE_MODE);
    c.dxva_mode = topo_u32(MF_TOPOLOGY_DXVA_MODE);

    // Validation.
    bool any_branch = false;
    for (usize i = 0; i < nodes.size(); ++i) {
        const auto& v = nodes[i];
        if (static_cast<MfNodeType>(v.type) == MfNodeType::Output) {
            if (v.object) {
                const GuestAddr ss = c.qi(v.object, IID_IMFStreamSink);
                if (ss) (void)rt.release(m, ss);
                else if (GuestAddr a = c.qi(v.object, mft::IID_IMFActivate)) {
                    (void)rt.release(m, a);
                    return kMF_E_TOPO_SINK_ACTIVATES_UNSUPPORTED;
                }
            }
            if (const Item* mi = view_attr(v, MF_TOPONODE_CONNECT_METHOD); mi && mi->vt == kVtUi4) {
                if (mi->u32v & kMF_CONNECT_AS_OPTIONAL) return kMF_E_TOPO_UNSUPPORTED;
                if (mi->u32v & kMF_CONNECT_AS_OPTIONAL_BRANCH) {
                    const i32 up = v.inputs.empty() ? -1 : v.inputs[0].node;
                    if (up < 0 || static_cast<MfNodeType>(nodes[static_cast<usize>(up)].type) != MfNodeType::Tee)
                        return kMF_E_TOPO_UNSUPPORTED;
                }
            }
        }
        if (static_cast<MfNodeType>(v.type) == MfNodeType::SourceStream)
            for (const auto& o : v.outputs)
                if (o.node >= 0) any_branch = true;
    }
    if (!any_branch) return kMF_E_TOPO_UNSUPPORTED;

    // The copies.
    c.dropped.assign(nodes.size(), false);
    for (const auto& v : nodes) {
        NodePtr n = c.new_node(static_cast<MfNodeType>(v.type));
        if (!n) return E_OUTOFMEMORY_HR;
        // The partial's id, object, attributes and pref types.
        const GuestAddr cell = c.cell_of(n);
        // SetTopoNodeID(TOPOID): a 64-bit by-value argument, two stack slots on x86
        // (one slot left the high half to whatever the stack held: the copies'
        // ids then differed from the partial's on x86).
        if (m.cpu_is_64bit()) (void)c.vcall(cell, 37, {v.id});
        else (void)c.vcall(cell, 37, {v.id & 0xFFFFFFFFull, v.id >> 32});
        if (v.object) n->host_set_object(m, v.object);
        n->attrs.assign(m, v.attributes);
        for (u32 i = 0; i < v.input_prefs.size(); ++i)
            if (v.input_prefs[i]) (void)c.vcall(cell, kNodeSetInputPref, {i, v.input_prefs[i]});
        for (u32 i = 0; i < v.output_prefs.size(); ++i)
            if (v.output_prefs[i]) (void)c.vcall(cell, kNodeSetOutputPref, {i, v.output_prefs[i]});
        c.full.push_back(n);
    }

    // Branches, depth first from each source node in the partial's order.
    for (usize i = 0; i < nodes.size(); ++i) {
        const auto& v = nodes[i];
        if (static_cast<MfNodeType>(v.type) != MfNodeType::SourceStream) continue;
        emit(c.full[i]);
        bool connected = false;
        for (const auto& o : v.outputs) connected |= o.node >= 0;
        if (!connected) continue;
        Up up;
        up.node = c.full[i];
        up.fixed = true;
        const u32 hr = source_types(v, up.types);
        if (!failed(hr) && !up.types.empty() && is_video(up.types[0])) c.video_sources.push_back(c.full[i].get());
        if (failed(hr)) {
            set_error(static_cast<i32>(i), hr, nullptr);
            return hr;
        }
        c.path.clear();
        const usize before = c.decoders.size();
        const u32 h2 = walk(static_cast<i32>(i), up);
        if (failed(h2)) return h2;
        // A source directly followed by an inserted decoder leaves the marks
        // to the decoder.
        const auto outs = c.full[i]->outputs();
        bool decoder_next = false;
        if (!outs.empty() && outs[0].peer) {
            auto peer = rt.table.find_as<MfTopologyNodeObject>(outs[0].peer);
            for (usize d = before; d < c.decoders.size(); ++d)
                if (peer.get() == c.decoders[d] && peer->attrs.get(MF_TOPONODE_DECODER)) decoder_next = true;
        }
        if (decoder_next) c.unmarked_sources.push_back(c.full[i].get());
    }
    for (usize i = 0; i < nodes.size(); ++i)
        if (!c.dropped[i]) emit(c.full[i]);

    // Node attributes.
    for (const NodePtr& n : c.order) {
        switch (static_cast<MfNodeType>(n->type())) {
            case MfNodeType::SourceStream: {
                const bool marks = !c.no_marks && std::find(c.unmarked_sources.begin(), c.unmarked_sources.end(), n.get()) ==
                                                        c.unmarked_sources.end();
                if (marks) {
                    n->attrs.set_u32(m, MF_TOPONODE_MARKIN_HERE, 1);
                    n->attrs.set_u32(m, MF_TOPONODE_MARKOUT_HERE, 1);
                }
                if (!n->attrs.get(MF_TOPONODE_MEDIASTART)) n->attrs.set_u64(m, MF_TOPONODE_MEDIASTART, 0);
                // MF_TOPOLOGY_STATIC_PLAYBACK_OPTIMIZATIONS: the video source
                // node gets CODECAPI_AVDecVideoSWPowerLevel =
                // eAVDecVideoSWPowerLevel_VideoQuality (codecapi.h; recorded "attrs
                // STATIC_PLAYBACK_OPTIMIZATIONS 1 node 0 attrs
                // CODECAPI_AVDecVideoSWPowerLevel -> u32=100"). The two private
                // keys Windows writes beside it ({e447df03-...}, {e447df06-...},
                // in no SDK header) are not written: no contract names them.
                if (c.static_opt && std::find(c.video_sources.begin(), c.video_sources.end(), n.get()) != c.video_sources.end())
                    n->attrs.set_u32(m, kCodecApiAVDecVideoSWPowerLevel, 100);
                break;
            }
            case MfNodeType::Output:
                if (!n->attrs.get(MF_TOPONODE_STREAMID)) n->attrs.set_u32(m, MF_TOPONODE_STREAMID, 0);
                break;
            case MfNodeType::Transform: {
                bool marks = !c.no_marks && std::find(c.decoders.begin(), c.decoders.end(), n.get()) != c.decoders.end();
                if (marks && !n->attrs.get(MF_TOPONODE_DECODER)) {
                    // An application's decoder is marked only when the loader
                    // inserted a node after it: recorded "xform decoder
                    // IMFTransform RGB32 node 1 attrs MF_TOPONODE_MARKIN_HERE"
                    // (a converter follows), none on "sw session full node 1"
                    // (straight into the EVR) or "xform decoder IMFActivate
                    // NV12 node 1" (straight into the grabber).
                    marks = false;
                    const auto outs = n->outputs();
                    if (!outs.empty() && outs[0].peer) {
                        auto peer = rt.table.find_as<MfTopologyNodeObject>(outs[0].peer);
                        bool given = false;
                        for (const NodePtr& f : c.full) given = given || f.get() == peer.get();
                        marks = peer && !given;
                    }
                }
                if (marks) {
                    n->attrs.set_u32(m, MF_TOPONODE_MARKIN_HERE, 1);
                    n->attrs.set_u32(m, MF_TOPONODE_MARKOUT_HERE, 1);
                }
                break;
            }
            default: break;
        }
    }

    // The topology.
    MfSessionState& st = c.mgr.session_state();
    auto topo = std::make_shared<MfTopologyObject>(rt, st, c.view.id);
    const GuestAddr tcell = rt.table.create(m, topo, MfIface::Topology);
    if (tcell == 0) return E_OUTOFMEMORY_HR;
    topo->attrs.assign(m, c.view.attributes);
    topo->attrs.set_u32(m, MF_TOPOLOGY_RESOLUTION_STATUS, 0);
    for (const NodePtr& n : c.order) {
        const u32 hr = topo->host_add(m, c.cell_of(n));
        if (failed(hr)) {
            (void)rt.release(m, tcell);
            return hr;
        }
    }
    out_topology = tcell;
    return S_OK_HR;
}

}  // namespace

std::optional<MfIface> MfTopoLoaderObject::query(const MfGuid& iid) const {
    // Recorded (== Sink identity): the loader answers IMFTopoLoader only.
    if (iid == IID_IMFTopoLoader) return MfIface::TopoLoader;
    return std::nullopt;
}

u64 MfTopoLoaderObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    if (slot != 3) return 0x80004001u;  // E_NOTIMPL: IMFTopoLoader has one method
    // Load(IMFTopology* pInputTopo, IMFTopology** ppOutputTopo, IMFTopology* pCurrentTopo).
    const GuestAddr in = m.arg_ptr(1), out = m.arg_ptr(2), cur = m.arg_ptr(3);
    if (in == 0 || out == 0) return E_POINTER_HR;  // recorded "Load(NULL) / (NULL out) -> 80004003"
    GuestAddr full = 0;
    const u32 hr = mf_topo_load(m_mgr, m, in, cur, full);
    if (m.write_ptr(out, full).is_err()) {
        if (full) (void)m_mgr.runtime().release(m, full);
        return E_POINTER_HR;
    }
    return hr;
}

u32 mf_topo_load(MfPlatManager& mgr, Marshaler& m, GuestAddr partial, GuestAddr current, GuestAddr& full) {
    (void)current;  // never reused (recorded "pCurrentTopo transforms: N same object: 0")
    full = 0;
    if (partial == 0) return E_POINTER_HR;
    Ctx c(mgr, m);
    const u32 hr = mf_read_topology(c.rt, m, partial, c.view);
    if (failed(hr)) return hr;
    Resolver r(c);
    return r.run(full);
}

u32 mf_create_topo_loader(MfPlatManager& mgr, Marshaler& m, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;
    MfRuntime& rt = mgr.runtime();
    auto l = std::make_shared<MfTopoLoaderObject>(mgr);
    const GuestAddr cell = rt.table.create(m, l, MfIface::TopoLoader);
    if (cell == 0) return E_OUTOFMEMORY_HR;
    if (m.write_ptr(out, cell).is_err()) {
        (void)rt.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

} // namespace vitreo::winapi::mf
