// IMFTopology, IMFTopologyNode, MFGetTopoNodeCurrentType and MfTopologyView,
// replaying mf_m6_session_probe{64,32}.expected sections == Topology objects,
// == Topology nodes and == Topology clone
// (tools/oracle_probe/mf_m6_session_probe.c). Each test repeats the probe's
// calls in the probe's order and checks every row it reaches by name.
#include "mf_platform_fixture.hpp"
#include "mf_oracle_replay.hpp"

#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mf/mf_topology.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "vitreo/com_iids.hpp"

#include <string>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

namespace ms = vitreo::winapi::mfsession;
namespace mg = vitreo::winapi::mfguid;

constexpr u32 kPid = 0x00000ABCu;
constexpr u32 E_FAIL_HR = 0x80004005u;

// IMFTopology / IMFTopologyNode slots (mf_vtable_table.inc).
enum : u32 { GetTopologyID = 33, AddNode, RemoveNode, GetNodeCount, GetNode, Clear, TCloneFrom, GetNodeByID,
             GetSourceNodeCollection, GetOutputNodeCollection };
enum : u32 { SetObject = 33, GetObject, GetNodeType, GetTopoNodeID, SetTopoNodeID, GetInputCount, GetOutputCount,
             ConnectOutput, DisconnectOutput, GetInput, GetOutput, SetOutputPrefType, GetOutputPrefType,
             SetInputPrefType, GetInputPrefType, NCloneFrom };
enum : u32 { AttrGetUINT32 = 7, AttrSetUINT32 = 21, AttrGetCount = 30, AttrSetUnknown = 27, AttrDeleteItem = 19 };

class MfTopologyTest : public MfPlatformFixture {
protected:
    void SetUp() override {
        MfPlatformFixture::SetUp();
        mgr.services().process_id = [] { return kPid; };
        rec = Recording::load("mf_m6_session_probe", is64 ? 64 : 32);
    }

    // ---- recorded rows ----------------------------------------------------
    void expect(const std::string& name, u32 hr_got, const std::string& sec) {
        const Row r = rec.row(name, sec);
        EXPECT_EQ(hr_got, r.hr) << r.line;
    }
    void expect(const std::string& name, u32 hr_got, const std::string& rest, const std::string& sec) {
        const Row r = rec.row(name, sec);
        EXPECT_EQ(hr_got, r.hr) << r.line;
        EXPECT_EQ(rest, r.rest) << r.line;
    }
    void expect_fact(const std::string& name, const std::string& value, const std::string& sec) {
        bool found = false;
        for (const auto& l : rec.section(sec)) {
            if (l.rfind(name + ": ", 0) == 0) {
                found = true;
                EXPECT_EQ(l.substr(name.size() + 2), value) << l;
                break;
            }
        }
        EXPECT_TRUE(found) << "no recorded fact '" << name << "'";
    }

    // ---- objects ------------------------------------------------------------
    GuestAddr topo() {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mf_create_topology(mgr, marshaler, out), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    GuestAddr node(u32 type) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mf_create_topology_node(mgr, marshaler, type, out), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    GuestAddr media_type(const MfGuid& major, const MfGuid& sub) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::MediaType, out), S_OK_HR);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
        auto o = mgr.table().find_as<MfAttributeObject>(t);
        o->attrs.set_guid(marshaler, mg::MF_MT_MAJOR_TYPE, major);
        o->attrs.set_guid(marshaler, mg::MF_MT_SUBTYPE, sub);
        return t;
    }
    u32 refs(MfIface iface, GuestAddr cell) {
        (void)add_ref(iface, cell);
        return release(iface, cell);
    }
    u32 rel(GuestAddr cell) { return cell ? mgr.runtime().release(marshaler, cell) : 0; }
    u64 node_id(GuestAddr n) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(hr(MfIface::TopologyNode, n, GetTopoNodeID, {out}), S_OK_HR);
        return rd64(out);
    }
    u64 topo_id(GuestAddr t) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(hr(MfIface::Topology, t, GetTopologyID, {out}), S_OK_HR);
        return rd64(out);
    }
    std::vector<u64> q(u64 v) {
        std::vector<u64> a;
        push64(a, v);
        return a;
    }
    /// The probe's id_step(): "+1", "-2" within 16, else "other".
    static std::string step(u64 a, u64 b) {
        const i64 d = static_cast<i64>(b - a);
        if (d >= -16 && d <= 16) return (d >= 0 ? "+" : "") + std::to_string(d);
        return "other";
    }
    static std::string hi_text(u64 id) {
        const u32 hi = static_cast<u32>(id >> 32);
        return hi == 0 ? "zero" : hi == kPid ? "pid" : "other";
    }
    u32 counts(GuestAddr n, bool output) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(hr(MfIface::TopologyNode, n, output ? GetOutputCount : GetInputCount, {out}), S_OK_HR);
        return rd32(out);
    }
    void expect_counts(const std::string& prefix, GuestAddr n, const std::string& sec) {
        expect(prefix + " inputs", S_OK_HR, std::to_string(counts(n, false)), sec);
        expect(prefix + " outputs", S_OK_HR, std::to_string(counts(n, true)), sec);
    }
    /// GetOutput / GetInput: the HRESULT, the peer and its port.
    u32 link(GuestAddr n, bool output, u32 index, GuestAddr& peer, u32& port) {
        const GuestAddr pn = alloc(8), pi = alloc(4);
        (void)memory.write_u64(pn, 0);
        const u32 h = hr(MfIface::TopologyNode, n, output ? GetOutput : GetInput, {index, pn, pi});
        peer = static_cast<GuestAddr>(rd_ptr(pn));
        port = rd32(pi);
        return h;
    }
    std::string link_text(u32 h, GuestAddr peer, GuestAddr want) {
        if (peer == 0) return "null";
        const std::string r = peer == want ? "same" : "other";
        (void)h;
        return r;
    }
    u32 pref(GuestAddr n, bool output, u32 index, GuestAddr& t) {
        const GuestAddr out = alloc(8);
        (void)memory.write_u64(out, 0);
        const u32 h = hr(MfIface::TopologyNode, n, output ? GetOutputPrefType : GetInputPrefType, {index, out});
        t = static_cast<GuestAddr>(rd_ptr(out));
        return h;
    }
    /// MFGetTopoNodeCurrentType: the HRESULT and the type written.
    u32 current(GuestAddr n, u32 stream, bool output, GuestAddr& t) {
        const GuestAddr out = alloc(8);
        (void)memory.write_u64(out, 0);
        const u32 h = mf_get_topo_node_current_type(mgr, marshaler, n, stream, output ? 1u : 0u, out);
        t = static_cast<GuestAddr>(rd_ptr(out));
        return h;
    }
    std::string same_text(GuestAddr got, GuestAddr want) {
        if (got == 0) return "null";
        return got == want ? "same" : "other";
    }
    void set_unknown(GuestAddr n, const MfGuid& key, GuestAddr punk) {
        auto o = mgr.table().find_as<MfAttributeObject>(n);
        MfAttributeStore::Item it;
        it.key = key;
        it.vt = kVtUnknown;
        it.punk = punk;
        o->attrs.set(marshaler, it);
    }
    /// A guest stream descriptor: IMFStreamDescriptor whose handler's
    /// GetCurrentMediaType returns @p current (0: MF_E_NOT_INITIALIZED).
    GuestAddr fake_sd(GuestAddr current) {
        const GuestAddr handler = make_fake({MfObjectTable::iid(MfIface::MediaTypeHandler)});
        fake(handler).slots[7] = [this, current](Marshaler& m, const u64* a, usize) -> u32 {
            if (current == 0) return ms::kMF_E_NOT_INITIALIZED;
            mgr.runtime().add_ref(m, current);
            return m.write_ptr(static_cast<GuestAddr>(a[1]), current).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        const GuestAddr sd = make_fake({ms::IID_IMFStreamDescriptor});
        fake(sd).slots[34] = [this, handler](Marshaler& m, const u64* a, usize) -> u32 {
            fake(handler).refs++;
            return m.write_ptr(static_cast<GuestAddr>(a[1]), handler).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        return sd;
    }

    Recording rec;
};

// ----------------------------------------------------------------- objects

TEST_P(MfTopologyTest, ObjectsRowsReplay) {
    const std::string S = "Topology objects";
    expect("MFCreateTopology(NULL)", mf_create_topology(mgr, marshaler, 0), S);
    const GuestAddr t1 = topo(), t2 = topo(), t3 = topo();
    expect("GetTopologyID(NULL)", hr(MfIface::Topology, t1, GetTopologyID, {0}), S);
    const u64 a = topo_id(t1), b = topo_id(t2), c = topo_id(t3);
    expect_fact("topology id high", hi_text(a), S);
    expect_fact("topology id t1->t2", step(a, b), S);
    expect_fact("topology id t2->t3", step(b, c), S);
    expect_fact("topology id nonzero", a ? "yes" : "no", S);
    expect_fact("topology id stable", topo_id(t1) == a ? "yes" : "no", S);
    for (const auto& [iid, name] : std::vector<std::pair<MfGuid, std::string>>{
             {MfObjectTable::iid(MfIface::Attributes), "IID_IMFAttributes"},
             {ms::IID_IMFTopology, "IID_IMFTopology"},
             {ms::IID_IMFTopologyNode, "IID_IMFTopologyNode"},
             {ms::IID_IMFGetService, "IID_IMFGetService"},
             {ms::IID_IMFShutdown, "IID_IMFShutdown"},
             {ms::IID_IMFMediaEventGenerator, "IID_IMFMediaEventGenerator"},
             {kIID_IMarshal, "{00000003-0000-0000-c000-000000000046}"},
             {kIID_IPersistStream, "{00000109-0000-0000-c000-000000000046}"},
             {kIID_IPersist, "{0000010c-0000-0000-c000-000000000046}"}}) {
        const auto [h, p] = qi(MfIface::Topology, t1, iid);
        expect("topology QI " + name, h, S);
        if (p) (void)rel(p);
    }
    const GuestAddr cnt = out_ptr();
    expect("fresh GetCount", hr(MfIface::Topology, t1, AttrGetCount, {cnt}), std::to_string(rd32(cnt)), S);
    const GuestAddr wc = out_ptr();
    expect("fresh GetNodeCount", hr(MfIface::Topology, t1, GetNodeCount, {wc}), std::to_string(memory.read_u16(wc).value()), S);
    expect("GetNodeCount(NULL)", hr(MfIface::Topology, t1, GetNodeCount, {0}), S);
    const GuestAddr src = node(1), out = node(0), xf = node(2), tee = node(3), absent = node(0);
    const GuestAddr nodes[4] = {src, out, xf, tee};
    expect("AddNode(NULL)", hr(MfIface::Topology, t1, AddNode, {0}), S);
    expect("AddNode out", hr(MfIface::Topology, t1, AddNode, {out}), S);
    expect("AddNode out again", hr(MfIface::Topology, t1, AddNode, {out}), S);
    expect("AddNode src", hr(MfIface::Topology, t1, AddNode, {src}), S);
    expect("AddNode xf", hr(MfIface::Topology, t1, AddNode, {xf}), S);
    expect("AddNode tee", hr(MfIface::Topology, t1, AddNode, {tee}), S);
    expect("GetNodeCount after 4", hr(MfIface::Topology, t1, GetNodeCount, {wc}), std::to_string(memory.read_u16(wc).value()), S);
    for (u32 i = 0; i < 4; ++i) {
        const GuestAddr o = out_ptr();
        const u32 h = hr(MfIface::Topology, t1, GetNode, {i, o});
        std::string which = "other";
        for (int j = 0; j < 4; ++j) if (rd_ptr(o) == nodes[j]) which = "node" + std::to_string(j);
        expect("GetNode(" + std::to_string(i) + ")", h, which, S);
        (void)rel(static_cast<GuestAddr>(rd_ptr(o)));
    }
    {
        const GuestAddr o = alloc(8);
        (void)memory.write_u64(o, 0);
        expect("GetNode(count)", hr(MfIface::Topology, t1, GetNode, {4, o}), rd_ptr(o) ? "set" : "null", S);
        expect("GetNode(0, NULL)", hr(MfIface::Topology, t1, GetNode, {0, 0}), S);
    }
    {
        auto args = q(node_id(out));
        const GuestAddr o = alloc(8);
        (void)memory.write_u64(o, 0);
        args.push_back(o);
        expect("GetNodeByID(out)", hr(MfIface::Topology, t1, GetNodeByID, args), same_text(static_cast<GuestAddr>(rd_ptr(o)), out), S);
        (void)rel(static_cast<GuestAddr>(rd_ptr(o)));
        args = q(node_id(absent));
        (void)memory.write_u64(o, 0);
        args.push_back(o);
        expect("GetNodeByID(absent)", hr(MfIface::Topology, t1, GetNodeByID, args), rd_ptr(o) ? "set" : "null", S);
    }
    expect("RemoveNode(NULL)", hr(MfIface::Topology, t1, RemoveNode, {0}), S);
    expect("RemoveNode(absent)", hr(MfIface::Topology, t1, RemoveNode, {absent}), S);
    const auto coll_rows = [&](const std::string& prefix, GuestAddr t, u32 slot, const std::vector<GuestAddr>& known) {
        const GuestAddr o = out_ptr();
        const u32 h = hr(MfIface::Topology, t, slot, {o});
        const GuestAddr c = static_cast<GuestAddr>(rd_ptr(o));
        const GuestAddr n = out_ptr();
        EXPECT_EQ(hr(MfIface::Collection, c, 3, {n}), S_OK_HR);
        expect(prefix + " count", h, std::to_string(rd32(n)), S);
        for (u32 i = 0; i < rd32(n); ++i) {
            const GuestAddr e = out_ptr();
            const u32 eh = hr(MfIface::Collection, c, 4, {i, e});
            std::string which = "other";
            for (usize j = 0; j < known.size(); ++j) if (rd_ptr(e) == known[j]) which = "node" + std::to_string(j);
            expect(prefix + " [" + std::to_string(i) + "]", eh, which, S);
            (void)rel(static_cast<GuestAddr>(rd_ptr(e)));
        }
        (void)rel(c);
    };
    coll_rows("GetSourceNodeCollection", t1, GetSourceNodeCollection, {src, out, xf, tee});
    coll_rows("GetOutputNodeCollection", t1, GetOutputNodeCollection, {src, out, xf, tee});
    expect("GetSourceNodeCollection(NULL)", hr(MfIface::Topology, t1, GetSourceNodeCollection, {0}), S);
    {
        const GuestAddr out2 = node(0), src2 = node(1);
        for (GuestAddr n : {out2, src, out, src2}) (void)hr(MfIface::Topology, t2, AddNode, {n});
        coll_rows("two outputs GetOutputNodeCollection", t2, GetOutputNodeCollection, {src, out, out2, src2, xf, tee});
        coll_rows("two sources GetSourceNodeCollection", t2, GetSourceNodeCollection, {src, out, out2, src2, xf, tee});
        expect("node in two topologies count t2", hr(MfIface::Topology, t2, GetNodeCount, {wc}), std::to_string(memory.read_u16(wc).value()), S);
        expect("RemoveNode(src) from t2", hr(MfIface::Topology, t2, RemoveNode, {src}), S);
        expect("t2 count after remove", hr(MfIface::Topology, t2, GetNodeCount, {wc}), std::to_string(memory.read_u16(wc).value()), S);
        expect("t1 count after t2 remove", hr(MfIface::Topology, t1, GetNodeCount, {wc}), std::to_string(memory.read_u16(wc).value()), S);
        const GuestAddr o = out_ptr();
        const u32 h = hr(MfIface::Topology, t2, GetNode, {0, o});
        expect("t2 GetNode(0) after remove", h, same_text(static_cast<GuestAddr>(rd_ptr(o)), out2), S);
        (void)rel(static_cast<GuestAddr>(rd_ptr(o)));
        (void)rel(out2);
        (void)rel(src2);
    }
    (void)hr(MfIface::TopologyNode, src, ConnectOutput, {0, xf, 0});
    (void)hr(MfIface::TopologyNode, xf, ConnectOutput, {0, out, 0});
    expect("RemoveNode(xf) connected", hr(MfIface::Topology, t1, RemoveNode, {xf}), S);
    expect("src outputs after RemoveNode(xf)", S_OK_HR, std::to_string(counts(src, true)), S);
    expect("out inputs after RemoveNode(xf)", S_OK_HR, std::to_string(counts(out, false)), S);
    expect("count after RemoveNode", hr(MfIface::Topology, t1, GetNodeCount, {wc}), std::to_string(memory.read_u16(wc).value()), S);
    (void)hr(MfIface::Topology, t1, AttrSetUINT32, {put_guid(ms::MF_TOPOLOGY_DXVA_MODE), 1});
    expect("Clear", hr(MfIface::Topology, t1, Clear), S);
    expect("count after Clear", hr(MfIface::Topology, t1, GetNodeCount, {wc}), std::to_string(memory.read_u16(wc).value()), S);
    expect("attributes after Clear", hr(MfIface::Topology, t1, AttrGetCount, {cnt}), std::to_string(rd32(cnt)), S);
    expect("src outputs after Clear", S_OK_HR, std::to_string(counts(src, true)), S);
    expect_fact("topology id after Clear", topo_id(t1) == a ? "same" : "other", S);
    expect("node refcount after Clear (src)", S_OK_HR, std::to_string(refs(MfIface::TopologyNode, src)), S);
    // Reference counts across AddNode / ConnectOutput / topology release.
    {
        const GuestAddr rt = topo(), a1 = node(1), b1 = node(0);
        expect("refcount fresh node", S_OK_HR, std::to_string(refs(MfIface::TopologyNode, a1)), S);
        (void)hr(MfIface::Topology, rt, AddNode, {a1});
        expect("refcount after AddNode", S_OK_HR, std::to_string(refs(MfIface::TopologyNode, a1)), S);
        (void)hr(MfIface::TopologyNode, a1, ConnectOutput, {0, b1, 0});
        expect("refcount upstream after ConnectOutput", S_OK_HR, std::to_string(refs(MfIface::TopologyNode, a1)), S);
        expect("refcount downstream after ConnectOutput", S_OK_HR, std::to_string(refs(MfIface::TopologyNode, b1)), S);
        (void)hr(MfIface::Topology, rt, AddNode, {b1});
        (void)hr(MfIface::Topology, rt, RemoveNode, {a1});
        expect("refcount after RemoveNode", S_OK_HR, std::to_string(refs(MfIface::TopologyNode, a1)), S);
        const GuestAddr ty = media_type(mg::MFMediaType_Audio, mg::MFAudioFormat_PCM);
        (void)hr(MfIface::TopologyNode, b1, SetObject, {ty});
        expect("refcount object after SetObject", S_OK_HR, std::to_string(refs(MfIface::MediaType, ty)), S);
        (void)hr(MfIface::TopologyNode, a1, SetOutputPrefType, {0, ty});
        expect("refcount type after SetOutputPrefType", S_OK_HR, std::to_string(refs(MfIface::MediaType, ty)), S);
        (void)rel(rt);
        expect("refcount downstream after topology release", S_OK_HR, std::to_string(refs(MfIface::TopologyNode, b1)), S);
        (void)hr(MfIface::TopologyNode, a1, DisconnectOutput, {0});
        expect("refcount downstream after DisconnectOutput", S_OK_HR, std::to_string(refs(MfIface::TopologyNode, b1)), S);
        const GuestAddr mt1 = node(3);
        (void)hr(MfIface::TopologyNode, b1, ConnectOutput, {0, mt1, 0});
        expect("ConnectOutput(tee -> its upstream output node)", hr(MfIface::TopologyNode, mt1, ConnectOutput, {0, b1, 0}), S);
        (void)hr(MfIface::TopologyNode, a1, ConnectOutput, {0, mt1, 0});
        expect("ConnectOutput(tee -> source)", hr(MfIface::TopologyNode, mt1, ConnectOutput, {1, a1, 0}), S);
        expect("refcount tee in a loop", S_OK_HR, std::to_string(refs(MfIface::TopologyNode, mt1)), S);
        expect("refcount source in a loop", S_OK_HR, std::to_string(refs(MfIface::TopologyNode, a1)), S);
        (void)rel(mt1);
        expect("refcount type before node release", S_OK_HR, std::to_string(refs(MfIface::MediaType, ty)), S);
        (void)rel(b1);
        (void)rel(a1);
        // Recorded: the loop keeps the nodes (and their pref type) alive.
        expect("refcount type after node release", S_OK_HR, std::to_string(refs(MfIface::MediaType, ty)), S);
        (void)rel(ty);
    }
    {
        const GuestAddr ct = topo(), a1 = node(1), b1 = node(0);
        GuestAddr peer = 0;
        u32 port = 0;
        (void)hr(MfIface::Topology, ct, AddNode, {a1});
        (void)hr(MfIface::Topology, ct, AddNode, {b1});
        (void)hr(MfIface::TopologyNode, a1, ConnectOutput, {0, b1, 0});
        expect("connected pair refcount before Clear", S_OK_HR, std::to_string(refs(MfIface::TopologyNode, a1)), S);
        (void)hr(MfIface::Topology, ct, Clear);
        expect("connected pair refcount after Clear", S_OK_HR, std::to_string(refs(MfIface::TopologyNode, a1)), S);
        u32 h = link(a1, true, 0, peer, port);
        expect("connected pair GetOutput after Clear", h, peer ? "connected" : "null", S);
        (void)rel(peer);
        (void)hr(MfIface::Topology, ct, AddNode, {a1});
        (void)hr(MfIface::Topology, ct, AddNode, {b1});
        (void)rel(ct);
        expect("connected pair refcount after topology release", S_OK_HR, std::to_string(refs(MfIface::TopologyNode, a1)), S);
        h = link(a1, true, 0, peer, port);
        expect("connected pair GetOutput after topology release", h, peer ? "connected" : "null", S);
        (void)rel(peer);
        const GuestAddr ct2 = topo();
        (void)hr(MfIface::Topology, ct2, AddNode, {a1});
        (void)hr(MfIface::Topology, ct2, AddNode, {b1});
        (void)hr(MfIface::TopologyNode, a1, ConnectOutput, {0, b1, 0});
        (void)hr(MfIface::Topology, ct2, RemoveNode, {b1});
        h = link(a1, true, 0, peer, port);
        expect("upstream GetOutput after RemoveNode(downstream)", h, peer ? "connected" : "null", S);
        (void)rel(peer);
        h = link(b1, false, 0, peer, port);
        expect("removed GetInput after RemoveNode(downstream)", h, peer ? "connected" : "null", S);
        (void)rel(peer);
        (void)rel(ct2);
        (void)rel(a1);
        (void)rel(b1);
    }
    for (GuestAddr n : {src, out, xf, tee, absent}) (void)rel(n);
    for (GuestAddr t : {t1, t2, t3}) (void)rel(t);
}

// ----------------------------------------------------------------- nodes

TEST_P(MfTopologyTest, NodesRowsReplay) {
    const std::string S = "Topology nodes";
    static const char* kTypeNames[4] = {"MF_TOPOLOGY_OUTPUT_NODE", "MF_TOPOLOGY_SOURCESTREAM_NODE",
                                        "MF_TOPOLOGY_TRANSFORM_NODE", "MF_TOPOLOGY_TEE_NODE"};
    const GuestAddr t = topo();
    const u64 tid = topo_id(t);
    GuestAddr n[4];
    u64 ids[4];
    for (u32 i = 0; i < 4; ++i) {
        const GuestAddr o = out_ptr();
        expect(std::string("MFCreateTopologyNode(") + kTypeNames[i] + ")", mf_create_topology_node(mgr, marshaler, i, o), S);
        n[i] = static_cast<GuestAddr>(rd_ptr(o));
        const GuestAddr ty = out_ptr();
        expect(std::string(kTypeNames[i]) + " GetNodeType", hr(MfIface::TopologyNode, n[i], GetNodeType, {ty}), std::to_string(rd32(ty)), S);
        ids[i] = node_id(n[i]);
    }
    {
        const GuestAddr o = alloc(8);
        (void)memory.write_u64(o, 0);
        expect("MFCreateTopologyNode(4)", mf_create_topology_node(mgr, marshaler, 4, o), rd_ptr(o) ? "set" : "null", S);
        expect("MFCreateTopologyNode(0xFFFF)", mf_create_topology_node(mgr, marshaler, 0xFFFF, o), rd_ptr(o) ? "set" : "null", S);
        expect("MFCreateTopologyNode(out, NULL)", mf_create_topology_node(mgr, marshaler, 0, 0), S);
    }
    expect_fact("node id high", hi_text(ids[0]), S);
    expect_fact("node id topology->node0", step(tid, ids[0]), S);
    expect_fact("node id node0->node1", step(ids[0], ids[1]), S);
    expect_fact("node id node1->node2", step(ids[1], ids[2]), S);
    expect_fact("node id node2->node3", step(ids[2], ids[3]), S);
    {
        const GuestAddr t4 = topo();
        expect_fact("topology id after nodes node3->topology", step(ids[3], topo_id(t4)), S);
        expect_fact("topology id step from first topology", step(tid, topo_id(t4)), S);
        (void)rel(t4);
    }
    for (const auto& [iid, name] : std::vector<std::pair<MfGuid, std::string>>{
             {MfObjectTable::iid(MfIface::Attributes), "IID_IMFAttributes"},
             {ms::IID_IMFTopology, "IID_IMFTopology"},
             {ms::IID_IMFTopologyNode, "IID_IMFTopologyNode"},
             {ms::IID_IMFGetService, "IID_IMFGetService"},
             {ms::IID_IMFShutdown, "IID_IMFShutdown"},
             {ms::IID_IMFMediaEventGenerator, "IID_IMFMediaEventGenerator"},
             {kIID_IMarshal, "{00000003-0000-0000-c000-000000000046}"},
             {kIID_IPersistStream, "{00000109-0000-0000-c000-000000000046}"},
             {kIID_IPersist, "{0000010c-0000-0000-c000-000000000046}"}}) {
        const auto [h, p] = qi(MfIface::TopologyNode, n[0], iid);
        expect("node QI " + name, h, S);
        if (p) (void)rel(p);
    }
    expect("SetTopoNodeID(0x1234)", hr(MfIface::TopologyNode, n[1], SetTopoNodeID, q(0x1234)), S);
    expect("GetTopoNodeID after Set", S_OK_HR, std::to_string(node_id(n[1])), S);
    expect("GetTopoNodeID(NULL)", hr(MfIface::TopologyNode, n[1], GetTopoNodeID, {0}), S);
    (void)hr(MfIface::Topology, t, AddNode, {n[0]});
    expect("SetTopoNodeID(dup of added) not added", hr(MfIface::TopologyNode, n[2], SetTopoNodeID, q(ids[0])), S);
    expect("AddNode node with duplicate id", hr(MfIface::Topology, t, AddNode, {n[2]}), S);
    (void)hr(MfIface::TopologyNode, n[2], SetTopoNodeID, q(ids[2]));
    (void)hr(MfIface::Topology, t, AddNode, {n[1]});
    expect("SetTopoNodeID on added node", hr(MfIface::TopologyNode, n[1], SetTopoNodeID, q(0x5678)), S);
    {
        auto args = q(0x5678);
        const GuestAddr o = alloc(8);
        (void)memory.write_u64(o, 0);
        args.push_back(o);
        expect("GetNodeByID(new id)", hr(MfIface::Topology, t, GetNodeByID, args), rd_ptr(o) ? "found" : "null", S);
        (void)rel(static_cast<GuestAddr>(rd_ptr(o)));
    }
    (void)hr(MfIface::TopologyNode, n[1], SetTopoNodeID, q(ids[1]));
    const GuestAddr mt = media_type(mg::MFMediaType_Video, mg::MFVideoFormat_NV12);
    {
        const auto get_object = [&](GuestAddr nd, std::string& text) {
            const GuestAddr o = alloc(8);
            (void)memory.write_u64(o, 1);
            const u32 h = hr(MfIface::TopologyNode, nd, GetObject, {o});
            const u64 v = rd_ptr(o);
            text = v == 0 ? "null" : v == 1 ? "unchanged" : (v == mt ? "same" : "other");
            if (v > 1) (void)rel(static_cast<GuestAddr>(v));
            return h;
        };
        std::string text;
        expect("GetObject(NULL)", hr(MfIface::TopologyNode, n[0], GetObject, {0}), S);
        // The probe pre-filled the out pointer with 1: Windows wrote NULL.
        u32 h = get_object(n[0], text);
        expect("GetObject empty", h, text, S);
        expect("SetObject(type)", hr(MfIface::TopologyNode, n[0], SetObject, {mt}), S);
        h = get_object(n[0], text);
        expect("GetObject after Set", h, text, S);
        expect("SetObject(NULL)", hr(MfIface::TopologyNode, n[0], SetObject, {0}), S);
        h = get_object(n[0], text);
        expect("GetObject after Set(NULL)", h, text, S);
        expect("SetObject on tee", hr(MfIface::TopologyNode, n[3], SetObject, {mt}), S);
        (void)hr(MfIface::TopologyNode, n[3], SetObject, {0});
    }
    GuestAddr g = 0;
    expect("SetOutputPrefType(0) source", hr(MfIface::TopologyNode, n[1], SetOutputPrefType, {0, mt}), S);
    expect("SetOutputPrefType(3) source", hr(MfIface::TopologyNode, n[1], SetOutputPrefType, {3, mt}), S);
    expect("GetOutputPrefType(0) source", pref(n[1], true, 0, g), same_text(g, mt), S);
    (void)rel(g);
    expect("GetOutputPrefType(2) source between", pref(n[1], true, 2, g), g ? "set" : "null", S);
    expect("GetOutputPrefType(9) source", pref(n[1], true, 9, g), g ? "set" : "null", S);
    expect_counts("after SetOutputPrefType(3) source node", n[1], S);
    expect("SetOutputPrefType(0, NULL) source", hr(MfIface::TopologyNode, n[1], SetOutputPrefType, {0, 0}), S);
    expect("GetOutputPrefType(0) source after NULL", pref(n[1], true, 0, g), g ? "set" : "null", S);
    expect("SetInputPrefType(0) source", hr(MfIface::TopologyNode, n[1], SetInputPrefType, {0, mt}), S);
    expect("SetInputPrefType(2) source", hr(MfIface::TopologyNode, n[1], SetInputPrefType, {2, mt}), S);
    expect("GetInputPrefType(0) source", pref(n[1], false, 0, g), g ? "same" : "null", S);
    expect("GetInputPrefType(5) source", pref(n[1], false, 5, g), g ? "set" : "null", S);
    expect("SetInputPrefType(0) output", hr(MfIface::TopologyNode, n[0], SetInputPrefType, {0, mt}), S);
    expect("SetOutputPrefType(0) output", hr(MfIface::TopologyNode, n[0], SetOutputPrefType, {0, mt}), S);
    expect("SetOutputPrefType(0) tee", hr(MfIface::TopologyNode, n[3], SetOutputPrefType, {0, mt}), S);
    expect("SetOutputPrefType(3) tee", hr(MfIface::TopologyNode, n[3], SetOutputPrefType, {3, mt}), S);
    expect("SetInputPrefType(0) tee", hr(MfIface::TopologyNode, n[3], SetInputPrefType, {0, mt}), S);
    expect("SetInputPrefType(1) tee", hr(MfIface::TopologyNode, n[3], SetInputPrefType, {1, mt}), S);
    expect("GetOutputPrefType(1) tee", pref(n[3], true, 1, g), g ? "same" : "null", S);
    expect_counts("tee after pref types", n[3], S);
    expect("SetOutputPrefType(1) transform", hr(MfIface::TopologyNode, n[2], SetOutputPrefType, {1, mt}), S);
    expect("SetInputPrefType(1) transform", hr(MfIface::TopologyNode, n[2], SetInputPrefType, {1, mt}), S);
    expect_counts("transform after pref types", n[2], S);
    expect("GetOutputPrefType(0, NULL)", hr(MfIface::TopologyNode, n[3], GetOutputPrefType, {0, 0}), S);
    {
        const GuestAddr s = node(1), o = node(0), o2 = node(0), o3 = node(0), x = node(2), tn = node(3);
        GuestAddr peer = 0;
        u32 port = 0;
        expect_counts("fresh source", s, S);
        expect_counts("fresh output", o, S);
        expect_counts("fresh transform", x, S);
        expect_counts("fresh tee", tn, S);
        expect("ConnectOutput(output node -> transform)", hr(MfIface::TopologyNode, o, ConnectOutput, {0, x, 0}), S);
        expect("ConnectOutput(transform -> source node)", hr(MfIface::TopologyNode, x, ConnectOutput, {0, s, 0}), S);
        expect("ConnectOutput(source, 0, NULL)", hr(MfIface::TopologyNode, s, ConnectOutput, {0, 0, 0}), S);
        expect("ConnectOutput(source, 0, self)", hr(MfIface::TopologyNode, s, ConnectOutput, {0, s, 0}), S);
        expect("ConnectOutput(source -> output, index 5)", hr(MfIface::TopologyNode, s, ConnectOutput, {5, o, 0}), S);
        expect_counts("source after index 5", s, S);
        expect_counts("output after index 5", o, S);
        u32 h = link(s, true, 2, peer, port);
        expect("GetOutput(2) gap", h, peer ? "set" : "null", S);
        h = link(s, true, 5, peer, port);
        expect("GetOutput(5)", h, same_text(peer, o), S);
        expect("GetOutput(5) input index", h, std::to_string(port), S);
        (void)rel(peer);
        h = link(o, false, 0, peer, port);
        expect("GetInput(0) of output", h, same_text(peer, s), S);
        expect("GetInput(0) output index", h, std::to_string(port), S);
        (void)rel(peer);
        h = link(o, false, 1, peer, port);
        expect("GetInput(1) out of range", h, peer ? "set" : "null", S);
        h = link(s, true, 6, peer, port);
        expect("GetOutput(6) out of range", h, peer ? "set" : "null", S);
        expect("ConnectOutput(source, 5 -> o2) reconnect", hr(MfIface::TopologyNode, s, ConnectOutput, {5, o2, 0}), S);
        expect_counts("old downstream after reconnect", o, S);
        expect_counts("new downstream after reconnect", o2, S);
        h = link(o, false, 0, peer, port);
        expect("old downstream GetInput(0)", h, peer ? "set" : "null", S);
        expect("ConnectOutput(source, 0 -> o2 input 0) taken input", hr(MfIface::TopologyNode, s, ConnectOutput, {0, o2, 0}), S);
        expect_counts("source after taken input", s, S);
        h = link(s, true, 5, peer, port);
        expect("source GetOutput(5) after taken input", h, peer ? same_text(peer, o2) : "null", S);
        (void)rel(peer);
        expect("ConnectOutput(source -> o3 input 2)", hr(MfIface::TopologyNode, s, ConnectOutput, {1, o3, 2}), S);
        expect_counts("output after input 2", o3, S);
        expect("DisconnectOutput(unconnected 3)", hr(MfIface::TopologyNode, s, DisconnectOutput, {3}), S);
        expect("DisconnectOutput(out of range 9)", hr(MfIface::TopologyNode, s, DisconnectOutput, {9}), S);
        expect("DisconnectOutput(0)", hr(MfIface::TopologyNode, s, DisconnectOutput, {0}), S);
        expect_counts("source after DisconnectOutput(0)", s, S);
        expect_counts("o2 after DisconnectOutput(0)", o2, S);
        expect("DisconnectOutput(5)", hr(MfIface::TopologyNode, s, DisconnectOutput, {5}), S);
        expect_counts("source after DisconnectOutput(5)", s, S);
        expect("tee ConnectOutput(0)", hr(MfIface::TopologyNode, tn, ConnectOutput, {0, o, 0}), S);
        expect("tee ConnectOutput(1)", hr(MfIface::TopologyNode, tn, ConnectOutput, {1, o3, 0}), S);
        expect("source -> tee", hr(MfIface::TopologyNode, x, ConnectOutput, {0, tn, 0}), S);
        expect_counts("tee with two outputs", tn, S);
        expect_counts("transform -> tee", x, S);
        expect("CloneFrom(output <- transform)", hr(MfIface::TopologyNode, o, NCloneFrom, {x}), S);
        const GuestAddr ty = out_ptr();
        (void)hr(MfIface::TopologyNode, o, GetNodeType, {ty});
        expect("type after cross CloneFrom", S_OK_HR, std::to_string(rd32(ty)), S);
        expect("CloneFrom(NULL)", hr(MfIface::TopologyNode, o, NCloneFrom, {0}), S);
        for (GuestAddr d : {s, o, o2, o3, x, tn}) {
            for (u32 k = 0; k < 8; ++k) (void)hr(MfIface::TopologyNode, d, DisconnectOutput, {k});
        }
        for (GuestAddr d : {s, o, o2, o3, x, tn}) (void)rel(d);
    }
    // MFGetTopoNodeCurrentType before resolution (n[0] output, n[1] source,
    // n[2] transform, n[3] tee).
    {
        GuestAddr ct = 0;
        const GuestAddr pcm = media_type(mg::MFMediaType_Audio, mg::MFAudioFormat_PCM);
        expect("MFGetTopoNodeCurrentType(source, output) no descriptor", current(n[1], 0, true, ct), ct ? "set" : "null", S);
        expect("MFGetTopoNodeCurrentType(source, input)", current(n[1], 0, false, ct), ct ? "set" : "null", S);
        expect("MFGetTopoNodeCurrentType(output, input) no object", current(n[0], 0, false, ct), ct ? "set" : "null", S);
        expect("MFGetTopoNodeCurrentType(transform, input) no object", current(n[2], 0, false, ct), ct ? "set" : "null", S);
        expect("MFGetTopoNodeCurrentType(tee, input)", current(n[3], 0, false, ct), ct ? "set" : "null", S);
        (void)rel(ct);
        (void)hr(MfIface::TopologyNode, n[3], SetOutputPrefType, {0, pcm});
        expect("MFGetTopoNodeCurrentType(tee with output pref 0, input)", current(n[3], 0, false, ct), same_text(ct, pcm), S);
        (void)rel(ct);
        expect("MFGetTopoNodeCurrentType(tee, output)", current(n[3], 0, true, ct), ct ? "set" : "null", S);
        (void)rel(ct);
        expect("MFGetTopoNodeCurrentType(NULL node)", mf_get_topo_node_current_type(mgr, marshaler, 0, 0, 0, alloc(8)), S);
        const GuestAddr sd = fake_sd(pcm);
        set_unknown(n[0], ms::MF_TOPONODE_STREAM_DESCRIPTOR, sd);
        expect("MFGetTopoNodeCurrentType(output with SD attribute, input)", current(n[0], 0, false, ct), ct ? "set" : "null", S);
        expect("MFGetTopoNodeCurrentType(output with SD attribute current, input)", current(n[0], 0, false, ct), ct ? "set" : "null", S);
        expect("MFGetTopoNodeCurrentType(output, input 1)", current(n[0], 1, false, ct), ct ? "set" : "null", S);
        expect("MFGetTopoNodeCurrentType(output, output)", current(n[0], 0, true, ct), ct ? "set" : "null", S);
        (void)rel(pcm);
    }
    {
        const GuestAddr cnt = out_ptr();
        expect("fresh node attribute count", hr(MfIface::TopologyNode, n[2], AttrGetCount, {cnt}), std::to_string(rd32(cnt)), S);
    }
    (void)rel(mt);
    for (GuestAddr d : n) (void)rel(d);
    (void)rel(t);
}

/// The "current type ..." rows: each node kind over a component that behaves
/// as the recorded one did (a guest stream descriptor, MFT and stream sink).
TEST_P(MfTopologyTest, CurrentTypeRowsReplay) {
    const std::string S = "Topology nodes";
    const GuestAddr pcm = media_type(mg::MFMediaType_Audio, mg::MFAudioFormat_PCM);
    const GuestAddr nv = media_type(mg::MFMediaType_Video, mg::MFVideoFormat_NV12);
    GuestAddr ct = 0;
    const GuestAddr src = node(1);
    const GuestAddr sd = fake_sd(pcm);
    set_unknown(src, ms::MF_TOPONODE_STREAM_DESCRIPTOR, sd);
    expect("current type source SD+PD, input", current(src, 0, false, ct), same_text(ct, pcm), S);
    (void)hr(MfIface::TopologyNode, src, SetObject, {sd});
    expect("current type source with SD as object, input", current(src, 0, false, ct), same_text(ct, pcm), S);
    {
        const GuestAddr t2 = node(3);
        (void)hr(MfIface::TopologyNode, src, SetObject, {0});
        (void)hr(MfIface::TopologyNode, src, ConnectOutput, {0, t2, 0});
        expect("current type connected source output SD current", current(src, 0, true, ct), same_text(ct, pcm), S);
        (void)rel(ct);
        expect("current type connected source output 1", current(src, 1, true, ct), ct ? "set" : "null", S);
        expect("current type connected source input 0", current(src, 0, false, ct), ct ? "set" : "null", S);
        const GuestAddr sd2 = fake_sd(0);
        set_unknown(src, ms::MF_TOPONODE_STREAM_DESCRIPTOR, sd2);
        expect("current type connected source output SD without current", current(src, 0, true, ct), ct ? "set" : "null", S);
        set_unknown(src, ms::MF_TOPONODE_STREAM_DESCRIPTOR, pcm);
        expect("current type connected source output SD attribute not a descriptor", current(src, 0, true, ct), ct ? "set" : "null", S);
        (void)hr(MfIface::TopologyNode, src, AttrDeleteItem, {put_guid(ms::MF_TOPONODE_STREAM_DESCRIPTOR)});
        expect("current type connected source output no SD", current(src, 0, true, ct), ct ? "set" : "null", S);
        set_unknown(src, ms::MF_TOPONODE_STREAM_DESCRIPTOR, sd);
        (void)hr(MfIface::TopologyNode, src, DisconnectOutput, {0});
        expect("current type disconnected source output (count kept)", current(src, 0, true, ct), same_text(ct, pcm), S);
        (void)rel(ct);
        const GuestAddr bare = node(1);
        set_unknown(bare, ms::MF_TOPONODE_STREAM_DESCRIPTOR, sd);
        expect("current type unconnected source with input pref, output", current(bare, 0, true, ct), ct ? "set" : "null", S);
        (void)rel(ct);
        expect("current type unconnected source output, plain", current(bare, 0, true, ct), ct ? "set" : "null", S);
        (void)rel(ct);
        expect("current type unconnected source input, plain", current(bare, 0, false, ct), ct ? "set" : "null", S);
        (void)rel(bare);
        (void)rel(t2);
    }
    {
        const GuestAddr tee = node(3);
        expect("current type fresh tee input", current(tee, 0, false, ct), ct ? "set" : "null", S);
        expect("current type fresh tee input 3", current(tee, 3, false, ct), ct ? "set" : "null", S);
        expect("current type fresh tee output 1", current(tee, 1, true, ct), ct ? "set" : "null", S);
        (void)hr(MfIface::TopologyNode, tee, SetInputPrefType, {0, nv});
        expect("current type tee input with input pref", current(tee, 0, false, ct), same_text(ct, nv), S);
        (void)rel(ct);
        expect("current type tee output with input pref", current(tee, 0, true, ct), same_text(ct, nv), S);
        (void)rel(ct);
        (void)hr(MfIface::TopologyNode, tee, SetOutputPrefType, {1, pcm});
        expect("current type tee input 1 with output pref 1", current(tee, 1, false, ct), ct == pcm ? "same" : "null", S);
        (void)rel(ct);
        const GuestAddr tee2 = node(3);
        (void)hr(MfIface::TopologyNode, src, ConnectOutput, {0, tee2, 0});
        expect("current type tee fed by source, input", current(tee2, 0, false, ct), ct ? "set" : "null", S);
        (void)hr(MfIface::TopologyNode, src, DisconnectOutput, {0});
        (void)rel(tee2);
        (void)rel(tee);
    }
    {
        // A guest MFT: GetInputCurrentType / GetOutputCurrentType hand out a
        // copy (recorded "other"); no type c00d6d60; stream 1 c00d36b3.
        bool types_set = false;
        const GuestAddr copy = media_type(mg::MFMediaType_Audio, mg::MFAudioFormat_PCM);
        const GuestAddr mft = make_fake({MfObjectTable::iid(MfIface::Transform)});
        for (u32 slot : {17u, 18u}) {
            fake(mft).slots[slot] = [this, &types_set, copy](Marshaler& m, const u64* a, usize) -> u32 {
                if (static_cast<u32>(a[1]) != 0) return ms::kMF_E_INVALIDSTREAMNUMBER;
                if (!types_set) return 0xC00D6D60u;  // MF_E_TRANSFORM_TYPE_NOT_SET
                mgr.runtime().add_ref(m, copy);
                return m.write_ptr(static_cast<GuestAddr>(a[2]), copy).is_ok() ? S_OK_HR : E_POINTER_HR;
            };
        }
        const GuestAddr xf = node(2);
        (void)hr(MfIface::TopologyNode, xf, SetObject, {mft});
        expect("current type transform no types, input", current(xf, 0, false, ct), ct ? "set" : "null", S);
        types_set = true;
        expect("current type transform input", current(xf, 0, false, ct), same_text(ct, pcm), S);
        (void)rel(ct);
        expect("current type transform output", current(xf, 0, true, ct), same_text(ct, pcm), S);
        (void)rel(ct);
        expect("current type transform input 1", current(xf, 1, false, ct), ct ? "set" : "null", S);
        (void)hr(MfIface::TopologyNode, xf, SetObject, {nv});
        expect("current type transform holding a non-MFT, input", current(xf, 0, false, ct), ct ? "set" : "null", S);
        (void)rel(xf);
        (void)rel(copy);
    }
    {
        // A guest stream sink whose handler's current type is @c pcm.
        const GuestAddr handler = make_fake({MfObjectTable::iid(MfIface::MediaTypeHandler)});
        fake(handler).slots[7] = [this, pcm](Marshaler& m, const u64* a, usize) -> u32 {
            mgr.runtime().add_ref(m, pcm);
            return m.write_ptr(static_cast<GuestAddr>(a[1]), pcm).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        const GuestAddr ss = make_fake({ms::IID_IMFStreamSink});
        fake(ss).slots[9] = [this, handler](Marshaler& m, const u64* a, usize) -> u32 {
            fake(handler).refs++;
            return m.write_ptr(static_cast<GuestAddr>(a[1]), handler).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        const GuestAddr act = make_fake({MfObjectTable::iid(MfIface::Activate)});
        const GuestAddr out = node(0);
        (void)hr(MfIface::TopologyNode, out, SetObject, {ss});
        expect("current type output with stream sink, output", current(out, 0, true, ct), ct ? "set" : "null", S);
        expect("current type output with stream sink, output 1", current(out, 1, true, ct), ct ? "set" : "null", S);
        expect("current type output with stream sink, input", current(out, 0, false, ct), ct ? "set" : "null", S);
        (void)rel(ct);
        expect("current type output with stream sink input 1", current(out, 1, false, ct), ct ? "set" : "null", S);
        expect("current type output with stream sink input 5", current(out, 5, false, ct), ct ? "set" : "null", S);
        expect("current type output with stream sink input vs handler current", current(out, 0, false, ct), same_text(ct, pcm), S);
        (void)rel(ct);
        (void)hr(MfIface::TopologyNode, out, SetObject, {pcm});
        expect("current type output holding a non-sink, input", current(out, 0, false, ct), ct ? "set" : "null", S);
        (void)hr(MfIface::TopologyNode, out, SetObject, {act});
        expect("current type output holding an activate, output", current(out, 0, true, ct), ct ? "set" : "null", S);
        expect("current type output holding an activate, input", current(out, 0, false, ct), ct ? "set" : "null", S);
        (void)hr(MfIface::TopologyNode, out, SetObject, {0});
        expect("current type output without object, input", current(out, 0, false, ct), ct ? "set" : "null", S);
        (void)rel(out);
    }
    (void)rel(src);
    (void)rel(pcm);
    (void)rel(nv);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

// ----------------------------------------------------------------- clone

TEST_P(MfTopologyTest, CloneRowsReplay) {
    const std::string S = "Topology clone";
    const GuestAddr a = topo(), b = topo();
    const GuestAddr mt = media_type(mg::MFMediaType_Video, mg::MFVideoFormat_NV12);
    GuestAddr nd[6] = {node(1), node(2), node(0), node(1), node(3), node(0)};
    for (GuestAddr n : nd) (void)hr(MfIface::Topology, a, AddNode, {n});
    (void)hr(MfIface::TopologyNode, nd[0], ConnectOutput, {0, nd[1], 0});
    (void)hr(MfIface::TopologyNode, nd[1], ConnectOutput, {0, nd[2], 0});
    (void)hr(MfIface::TopologyNode, nd[3], ConnectOutput, {0, nd[4], 0});
    (void)hr(MfIface::TopologyNode, nd[4], ConnectOutput, {1, nd[5], 0});
    (void)hr(MfIface::TopologyNode, nd[1], SetObject, {mt});
    (void)hr(MfIface::TopologyNode, nd[2], AttrSetUINT32, {put_guid(ms::MF_TOPONODE_STREAMID), 3});
    (void)hr(MfIface::TopologyNode, nd[4], SetOutputPrefType, {1, mt});
    (void)hr(MfIface::Topology, a, AttrSetUINT32, {put_guid(ms::MF_TOPOLOGY_DXVA_MODE), 2});
    expect("CloneFrom(a)", hr(MfIface::Topology, b, TCloneFrom, {a}), S);
    expect("CloneFrom(NULL)", hr(MfIface::Topology, b, TCloneFrom, {0}), S);
    const u64 ida = topo_id(a);
    expect_fact("clone topology id", topo_id(b) == ida ? "same" : "other", S);
    const GuestAddr wc = out_ptr(), cnt = out_ptr(), v = out_ptr();
    expect("clone node count", hr(MfIface::Topology, b, GetNodeCount, {wc}), std::to_string(memory.read_u16(wc).value()), S);
    expect("clone attribute count", hr(MfIface::Topology, b, AttrGetCount, {cnt}), std::to_string(rd32(cnt)), S);
    expect("clone MF_TOPOLOGY_DXVA_MODE", hr(MfIface::Topology, b, AttrGetUINT32, {put_guid(ms::MF_TOPOLOGY_DXVA_MODE), v}), std::to_string(rd32(v)), S);
    for (u32 i = 0; i < 6; ++i) {
        const GuestAddr o = out_ptr();
        const u32 h = hr(MfIface::Topology, b, GetNode, {i, o});
        const GuestAddr cn = static_cast<GuestAddr>(rd_ptr(o));
        expect("clone node " + std::to_string(i), h,
               std::string("id ") + (node_id(cn) == node_id(nd[i]) ? "same" : "other") + " node " + same_text(cn, nd[i]), S);
        const auto obj = [&](GuestAddr n) {
            const GuestAddr p = alloc(8);
            (void)memory.write_u64(p, 0);
            (void)hr(MfIface::TopologyNode, n, GetObject, {p});
            const GuestAddr r = static_cast<GuestAddr>(rd_ptr(p));
            (void)rel(r);
            return r;
        };
        const GuestAddr o1 = obj(nd[i]), o2 = obj(cn);
        expect_fact("clone node " + std::to_string(i) + " object", (o1 || o2) ? (o1 == o2 ? "same" : "other") : "none", S);
        const u32 ic = counts(cn, false), oc = counts(cn, true);
        const std::string want = "clone node " + std::to_string(i) + " inputs " + std::to_string(ic) + " outputs " + std::to_string(oc);
        const auto lines = rec.section(S);
        EXPECT_NE(std::find(lines.begin(), lines.end(), want), lines.end()) << want;
        for (u32 k = 0; k < oc; ++k) {
            GuestAddr down = 0;
            u32 port = 0;
            const u32 lh = link(cn, true, k, down, port);
            const std::string name = "clone node " + std::to_string(i) + " output " + std::to_string(k);
            if (down) {
                auto args = q(node_id(down));
                const GuestAddr po = alloc(8);
                (void)memory.write_u64(po, 0);
                args.push_back(po);
                (void)hr(MfIface::Topology, b, GetNodeByID, args);
                const GuestAddr orig = static_cast<GuestAddr>(rd_ptr(po));
                char buf[160];
                std::snprintf(buf, sizeof buf, "%s -> %08x clone's node %s input %u", name.c_str(), lh,
                              orig ? (orig == down ? "same" : "other") : "absent", port);
                EXPECT_NE(std::find(lines.begin(), lines.end(), std::string(buf)), lines.end()) << buf;
                (void)rel(orig);
                (void)rel(down);
            } else {
                expect(name, lh, S);
            }
        }
        if (i == 2) expect("clone node 2 MF_TOPONODE_STREAMID", hr(MfIface::TopologyNode, cn, AttrGetUINT32, {put_guid(ms::MF_TOPONODE_STREAMID), v}), std::to_string(rd32(v)), S);
        if (i == 4) {
            GuestAddr pt = 0;
            expect("clone tee pref type 1", pref(cn, true, 1, pt), same_text(pt, mt), S);
            (void)rel(pt);
        }
        (void)rel(cn);
    }
    const GuestAddr c = topo(), extra = node(0);
    (void)hr(MfIface::Topology, c, AddNode, {extra});
    (void)hr(MfIface::Topology, c, AttrSetUINT32, {put_guid(ms::MF_TOPOLOGY_HARDWARE_MODE), 1});
    expect("CloneFrom(clone) into non-empty", hr(MfIface::Topology, c, TCloneFrom, {b}), S);
    expect("clone of clone node count", hr(MfIface::Topology, c, GetNodeCount, {wc}), std::to_string(memory.read_u16(wc).value()), S);
    fill(v, 8, 0xCC);
    const u32 kh = hr(MfIface::Topology, c, AttrGetUINT32, {put_guid(ms::MF_TOPOLOGY_HARDWARE_MODE), v});
    expect("clone of clone old attribute kept", kh, rd32(v) == 0xCCCCCCCCu ? "unchanged" : std::to_string(rd32(v)), S);
    expect_fact("clone of clone id", topo_id(c) == ida ? "same" : "other", S);
    {
        const GuestAddr o = out_ptr();
        (void)hr(MfIface::Topology, b, GetNode, {0, o});
        const GuestAddr cn = static_cast<GuestAddr>(rd_ptr(o));
        (void)hr(MfIface::TopologyNode, cn, DisconnectOutput, {0});
        expect("original outputs after clone disconnect", S_OK_HR, std::to_string(counts(nd[0], true)), S);
        (void)rel(cn);
    }
    (void)rel(extra);
    for (GuestAddr t : {a, b, c}) (void)rel(t);
    for (GuestAddr n : nd) (void)rel(n);
    (void)rel(mt);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

// ----------------------------------------------------------------- view

/// A guest topology of four nodes (source -> transform -> tee -> output,
/// tee output 1 unconnected with a pref type) reads into the same view as
/// the equivalent Vitreo topology.
TEST_P(MfTopologyTest, GuestTopologyIsReadThroughItsVtable) {
    const GuestAddr pcm = media_type(mg::MFMediaType_Audio, mg::MFAudioFormat_PCM);
    // Vitreo topology.
    const GuestAddr vt = topo();
    const GuestAddr vn[4] = {node(1), node(2), node(3), node(0)};
    for (GuestAddr n : vn) (void)hr(MfIface::Topology, vt, AddNode, {n});
    (void)hr(MfIface::TopologyNode, vn[0], ConnectOutput, {0, vn[1], 0});
    (void)hr(MfIface::TopologyNode, vn[1], ConnectOutput, {0, vn[2], 0});
    (void)hr(MfIface::TopologyNode, vn[2], ConnectOutput, {0, vn[3], 0});
    (void)hr(MfIface::TopologyNode, vn[2], SetOutputPrefType, {1, pcm});
    (void)hr(MfIface::TopologyNode, vn[1], SetObject, {pcm});
    (void)hr(MfIface::TopologyNode, vn[3], AttrSetUINT32, {put_guid(ms::MF_TOPONODE_STREAMID), 7});
    MfTopologyView want;
    ASSERT_EQ(mf_read_topology(mgr.runtime(), marshaler, vt, want), S_OK_HR);

    // The guest topology: the same shape through fake vtables.
    struct GNode {
        u32 type;
        u64 id;
        GuestAddr object;
        std::vector<std::pair<i32, u32>> in, out;
        std::vector<GuestAddr> out_prefs;
        std::vector<MfAttributeStore::Item> attrs;
        GuestAddr cell{0};
    };
    std::vector<GNode> gn(4);
    for (u32 i = 0; i < 4; ++i) {
        gn[i].type = want.nodes[i].type;
        gn[i].id = want.nodes[i].id;
        gn[i].object = want.nodes[i].object;
        for (const auto& l : want.nodes[i].inputs) gn[i].in.emplace_back(l.node, l.port);
        for (const auto& l : want.nodes[i].outputs) gn[i].out.emplace_back(l.node, l.port);
        gn[i].out_prefs = want.nodes[i].output_prefs;
        gn[i].attrs = want.nodes[i].attributes;
    }
    for (auto& g : gn) {
        g.cell = make_fake_attributes(g.attrs, {ms::IID_IMFTopologyNode});
    }
    const auto put_ptr = [this](Marshaler& m, u64 at, GuestAddr v, bool addref) -> u32 {
        if (addref && v) mgr.runtime().add_ref(m, v);
        return m.write_ptr(static_cast<GuestAddr>(at), v).is_ok() ? S_OK_HR : E_POINTER_HR;
    };
    for (auto& g : gn) {
        auto& f = fake(g.cell);
        GNode* self = &g;
        f.slots[34] = [=](Marshaler& m, const u64* a, usize) -> u32 {
            return self->object ? put_ptr(m, a[1], self->object, true) : E_FAIL_HR;
        };
        f.slots[35] = [=](Marshaler& m, const u64* a, usize) -> u32 {
            return m.write_u32(static_cast<GuestAddr>(a[1]), self->type).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[36] = [=](Marshaler& m, const u64* a, usize) -> u32 {
            return m.write_u64(static_cast<GuestAddr>(a[1]), self->id).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[38] = [=](Marshaler& m, const u64* a, usize) -> u32 {
            return m.write_u32(static_cast<GuestAddr>(a[1]), static_cast<u32>(self->in.size())).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[39] = [=](Marshaler& m, const u64* a, usize) -> u32 {
            return m.write_u32(static_cast<GuestAddr>(a[1]), static_cast<u32>(self->out.size())).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        for (u32 slot : {42u, 43u}) {
            f.slots[slot] = [=, this, &gn](Marshaler& m, const u64* a, usize) -> u32 {
                const auto& ports = slot == 42 ? self->in : self->out;
                const u32 k = static_cast<u32>(a[1]);
                if (k >= ports.size()) return E_INVALIDARG_HR;
                if (ports[k].first < 0) return ms::kMF_E_NOT_FOUND;
                const GuestAddr peer = gn[static_cast<usize>(ports[k].first)].cell;
                fake(peer).refs++;
                (void)m.write_ptr(static_cast<GuestAddr>(a[2]), peer);
                return m.write_u32(static_cast<GuestAddr>(a[3]), ports[k].second).is_ok() ? S_OK_HR : E_POINTER_HR;
            };
        }
        f.slots[45] = [=](Marshaler& m, const u64* a, usize) -> u32 {
            const u32 k = static_cast<u32>(a[1]);
            if (k >= self->out_prefs.size()) return E_INVALIDARG_HR;
            if (self->out_prefs[k] == 0) return E_FAIL_HR;
            return put_ptr(m, a[2], self->out_prefs[k], true);
        };
        f.slots[47] = [=](Marshaler&, const u64*, usize) -> u32 { return E_FAIL_HR; };
    }
    const GuestAddr gt = make_fake_attributes({}, {ms::IID_IMFTopology});
    fake(gt).slots[33] = [&](Marshaler& m, const u64* a, usize) -> u32 {
        return m.write_u64(static_cast<GuestAddr>(a[1]), want.id).is_ok() ? S_OK_HR : E_POINTER_HR;
    };
    fake(gt).slots[36] = [](Marshaler& m, const u64* a, usize) -> u32 {
        return m.write_u16(static_cast<GuestAddr>(a[1]), 4).is_ok() ? S_OK_HR : E_POINTER_HR;
    };
    fake(gt).slots[37] = [&](Marshaler& m, const u64* a, usize) -> u32 {
        const u32 k = static_cast<u32>(a[1]) & 0xFFFF;
        if (k >= gn.size()) return ms::kMF_E_INVALIDINDEX;
        fake(gn[k].cell).refs++;
        return m.write_ptr(static_cast<GuestAddr>(a[2]), gn[k].cell).is_ok() ? S_OK_HR : E_POINTER_HR;
    };
    MfTopologyView got;
    ASSERT_EQ(mf_read_topology(mgr.runtime(), marshaler, gt, got), S_OK_HR);
    ASSERT_EQ(got.nodes.size(), want.nodes.size());
    EXPECT_EQ(got.id, want.id);
    for (usize i = 0; i < got.nodes.size(); ++i) {
        SCOPED_TRACE(i);
        const auto& g = got.nodes[i];
        const auto& w = want.nodes[i];
        EXPECT_EQ(g.type, w.type);
        EXPECT_EQ(g.id, w.id);
        EXPECT_EQ(g.object, w.object);
        ASSERT_EQ(g.inputs.size(), w.inputs.size());
        ASSERT_EQ(g.outputs.size(), w.outputs.size());
        for (usize k = 0; k < g.inputs.size(); ++k) {
            EXPECT_EQ(g.inputs[k].node, w.inputs[k].node);
            EXPECT_EQ(g.inputs[k].port, w.inputs[k].port);
        }
        for (usize k = 0; k < g.outputs.size(); ++k) {
            EXPECT_EQ(g.outputs[k].node, w.outputs[k].node);
            EXPECT_EQ(g.outputs[k].port, w.outputs[k].port);
        }
        EXPECT_EQ(g.output_prefs, w.output_prefs);
        EXPECT_EQ(g.attributes.size(), w.attributes.size());
    }
    // The shape itself: source -> transform -> tee -(0)-> output, tee port 1 open.
    EXPECT_EQ(want.nodes[2].outputs.size(), 2u);
    EXPECT_EQ(want.nodes[2].outputs[0].node, 3);
    EXPECT_EQ(want.nodes[2].outputs[1].node, -1);
    EXPECT_EQ(want.nodes[2].output_prefs[1], pcm);
    got.release(mgr.runtime(), marshaler);
    want.release(mgr.runtime(), marshaler);
    for (auto& g : gn) EXPECT_EQ(fake(g.cell).refs, 1u);
    (void)rel(vt);
    for (GuestAddr n : vn) (void)rel(n);
    (void)rel(pcm);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

/// Releasing an acyclic graph frees every node; a loop of nodes outside any
/// topology keeps itself alive (recorded "refcount type after node release
/// -> 3": Windows does not break the cycle either).
TEST_P(MfTopologyTest, ReleaseFreesAcyclicGraphsAndKeepsLoops) {
    {
        const GuestAddr t = topo(), s = node(1), x = node(2), tee = node(3), o1 = node(0), o2 = node(0);
        for (GuestAddr n : {s, x, tee, o1, o2}) (void)hr(MfIface::Topology, t, AddNode, {n});
        (void)hr(MfIface::TopologyNode, s, ConnectOutput, {0, x, 0});
        (void)hr(MfIface::TopologyNode, x, ConnectOutput, {0, tee, 0});
        (void)hr(MfIface::TopologyNode, tee, ConnectOutput, {0, o1, 0});
        (void)hr(MfIface::TopologyNode, tee, ConnectOutput, {1, o2, 0});
        for (GuestAddr n : {s, x, tee, o1, o2}) (void)rel(n);
        EXPECT_GT(mgr.live_object_count(), baseline_objects);
        (void)rel(t);
        EXPECT_EQ(mgr.live_object_count(), baseline_objects);
    }
    {
        const GuestAddr a = node(0), tee = node(3);
        (void)hr(MfIface::TopologyNode, tee, ConnectOutput, {0, a, 0});
        EXPECT_EQ(hr(MfIface::TopologyNode, a, ConnectOutput, {0, tee, 0}), E_FAIL_HR);  // an output node has no output
        const GuestAddr s = node(1);
        (void)hr(MfIface::TopologyNode, s, ConnectOutput, {0, tee, 0});
        (void)hr(MfIface::TopologyNode, tee, ConnectOutput, {1, s, 0});
        const usize live = mgr.live_object_count();
        for (GuestAddr n : {a, tee, s}) (void)rel(n);
        EXPECT_EQ(mgr.live_object_count(), live);  // the loop keeps itself
    }
}

INSTANTIATE_TEST_SUITE_P(, MfTopologyTest, ::testing::Bool(), bits_name);

} // namespace
