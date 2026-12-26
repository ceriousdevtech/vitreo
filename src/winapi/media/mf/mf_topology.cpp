// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mf/mf_topology.hpp"

#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_collection.hpp"
#include "winapi/media/mfplat/mf_export_args.hpp"

#include <algorithm>
#include <cstdio>

namespace vitreo::winapi::inline mf {

namespace {

using namespace mfsession;

constexpr u32 S_OK_HR = 0;
constexpr u32 E_FAIL_HR = 0x80004005u;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_NOINTERFACE_HR = 0x80004002u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

/// A guest-implemented node or topology handed to a Vitreo topology method
/// (AddNode, ConnectOutput, CloneFrom): Windows' behaviour is not recorded.
u32 foreign_refused(const char* api) {
    static std::atomic<bool> once{false};
    if (!once.exchange(true)) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mf!%s: guest-implemented IMFTopology / IMFTopologyNode argument\n",
                     api);
    }
    return E_NOINTERFACE_HR;
}

} // namespace

// ---------------------------------------------------------------------------
// IMFTopologyNode
// ---------------------------------------------------------------------------

std::optional<MfIface> MfTopologyNodeObject::query(const MfGuid& iid) const {
    // Recorded (== Topology nodes "node QI ..."): IMFAttributes and
    // IMFTopologyNode only.
    if (iid == MfObjectTable::iid(MfIface::TopologyNode) || iid == MfObjectTable::iid(MfIface::Attributes)) {
        return MfIface::TopologyNode;
    }
    return std::nullopt;
}

u64 MfTopologyNodeObject::id() const {
    std::lock_guard<std::recursive_mutex> lock(m_state.graph);
    return m_id;
}

GuestAddr MfTopologyNodeObject::object() const {
    std::lock_guard<std::recursive_mutex> lock(m_state.graph);
    return m_object;
}

std::vector<MfTopologyNodeObject::Port> MfTopologyNodeObject::inputs() const {
    std::lock_guard<std::recursive_mutex> lock(m_state.graph);
    return m_inputs;
}

std::vector<MfTopologyNodeObject::Port> MfTopologyNodeObject::outputs() const {
    std::lock_guard<std::recursive_mutex> lock(m_state.graph);
    return m_outputs;
}

GuestAddr MfTopologyNodeObject::pref_type(bool output, u32 index) const {
    std::lock_guard<std::recursive_mutex> lock(m_state.graph);
    const auto& ports = output ? m_outputs : m_inputs;
    return index < ports.size() ? ports[index].pref : 0;
}

GuestAddr MfTopologyNodeObject::tee_input_pref() const {
    std::lock_guard<std::recursive_mutex> lock(m_state.graph);
    return m_tee_input_pref;
}

void MfTopologyNodeObject::release_all(Marshaler& m, const std::vector<GuestAddr>& drop) {
    for (GuestAddr p : drop) (void)m_rt.release(m, p);
}

void MfTopologyNodeObject::unlink_locked(bool output, u32 index, std::vector<GuestAddr>& drop) {
    auto& ports = output ? m_outputs : m_inputs;
    if (index >= ports.size() || ports[index].peer == 0) return;
    const Port port = ports[index];
    ports[index].peer = 0;
    ports[index].peer_index = 0;
    if (auto peer = m_rt.table.find_as<MfTopologyNodeObject>(port.peer)) {
        auto& theirs = output ? peer->m_inputs : peer->m_outputs;
        if (port.peer_index < theirs.size()) {
            theirs[port.peer_index].peer = 0;
            theirs[port.peer_index].peer_index = 0;
        }
    }
    // Recorded (== Topology objects "refcount ... after ConnectOutput"): a
    // link holds a reference on both nodes.
    drop.push_back(port.peer);
    drop.push_back(m_rt.table.primary_cell(*this));
}

void MfTopologyNodeObject::host_disconnect_all(Marshaler& m) {
    std::vector<GuestAddr> drop;
    {
        std::lock_guard<std::recursive_mutex> lock(m_state.graph);
        for (u32 i = 0; i < m_outputs.size(); ++i) unlink_locked(true, i, drop);
        for (u32 i = 0; i < m_inputs.size(); ++i) unlink_locked(false, i, drop);
    }
    release_all(m, drop);
}

void MfTopologyNodeObject::host_set_object(Marshaler& m, GuestAddr punk) {
    m_rt.add_ref(m, punk);
    GuestAddr old = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(m_state.graph);
        old = m_object;
        m_object = punk;
    }
    (void)m_rt.release(m, old);
}

u32 MfTopologyNodeObject::host_connect(Marshaler& m, u32 out, const std::shared_ptr<MfTopologyNodeObject>& down,
                                       u32 in) {
    // Recorded: an output node has no outputs ("ConnectOutput(output node
    // -> transform) -> 80004005"); a node cannot feed itself
    // ("ConnectOutput(source, 0, self) -> 80070057").
    if (m_type == static_cast<u32>(MfNodeType::Output)) return E_FAIL_HR;
    if (!down) return S_OK_HR;  // recorded "ConnectOutput(source, 0, NULL) -> 00000000"
    if (down.get() == this) return E_INVALIDARG_HR;
    std::vector<GuestAddr> drop;
    const GuestAddr self = m_rt.table.primary_cell(*this);
    const GuestAddr peer = m_rt.table.primary_cell(*down);
    if (self == 0 || peer == 0) return E_POINTER_HR;
    {
        std::lock_guard<std::recursive_mutex> lock(m_state.graph);
        // Reconnecting an output drops its old downstream link; taking an
        // input that is already connected steals it from its upstream
        // (recorded "... reconnect", "... taken input").
        unlink_locked(true, out, drop);
        down->unlink_locked(false, in, drop);
        if (m_outputs.size() <= out) m_outputs.resize(out + 1);
        if (down->m_inputs.size() <= in) down->m_inputs.resize(in + 1);
        m_outputs[out].peer = peer;
        m_outputs[out].peer_index = in;
        down->m_inputs[in].peer = self;
        down->m_inputs[in].peer_index = out;
        (void)m_rt.table.add_ref(peer);
        (void)m_rt.table.add_ref(self);
    }
    release_all(m, drop);
    return S_OK_HR;
}

u32 MfTopologyNodeObject::host_clone_from(Marshaler& m, const MfTopologyNodeObject& from) {
    // Learn IMFTopologyNode::CloneFrom: the two nodes must have the same type
    // (recorded "CloneFrom(output <- transform) -> c00d36b2"); the object
    // reference, the preferred types, the attributes and the TOPOID are
    // copied, the connections are not.
    if (from.m_type != m_type) return kMF_E_INVALIDREQUEST;
    if (&from == this) return S_OK_HR;
    std::vector<GuestAddr> drop;
    std::vector<GuestAddr> keep;
    {
        std::lock_guard<std::recursive_mutex> lock(m_state.graph);
        m_id = from.m_id;
        drop.push_back(m_object);
        m_object = from.m_object;
        keep.push_back(m_object);
        const auto copy = [&](std::vector<Port>& mine, const std::vector<Port>& theirs) {
            if (mine.size() < theirs.size()) mine.resize(theirs.size());
            for (usize i = 0; i < mine.size(); ++i) {
                drop.push_back(mine[i].pref);
                mine[i].pref = i < theirs.size() ? theirs[i].pref : 0;
                keep.push_back(mine[i].pref);
            }
        };
        copy(m_inputs, from.m_inputs);
        copy(m_outputs, from.m_outputs);
        drop.push_back(m_tee_input_pref);
        m_tee_input_pref = from.m_tee_input_pref;
        keep.push_back(m_tee_input_pref);
    }
    for (GuestAddr k : keep) m_rt.add_ref(m, k);
    release_all(m, drop);
    attrs.assign(m, from.attrs.items());
    return S_OK_HR;
}

void MfTopologyNodeObject::on_final_release(Marshaler& m) {
    // A node with a link is referenced by its peer, so its last release
    // finds no link left; only the object and the pref types remain.
    std::vector<GuestAddr> drop;
    {
        std::lock_guard<std::recursive_mutex> lock(m_state.graph);
        drop.push_back(m_object);
        m_object = 0;
        for (auto* ports : {&m_inputs, &m_outputs}) {
            for (auto& p : *ports) {
                drop.push_back(p.pref);
                p.pref = 0;
            }
        }
        drop.push_back(m_tee_input_pref);
        m_tee_input_pref = 0;
    }
    release_all(m, drop);
    MfAttributeObject::on_final_release(m);
}

u32 MfTopologyNodeObject::get_link(Marshaler& m, bool output) {
    const mfx::Args a(m, "pdpp");
    const u32 index = a.d(1);
    const GuestAddr node_out = a.p(2);
    const GuestAddr index_out = a.p(3);
    if (node_out == 0 || index_out == 0) return E_POINTER_HR;
    GuestAddr peer = 0;
    u32 peer_index = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(m_state.graph);
        const auto& ports = output ? m_outputs : m_inputs;
        // Recorded: past the port count E_INVALIDARG ("GetOutput(6) out of
        // range", "GetInput(1) out of range"), an unconnected port
        // MF_E_NOT_FOUND ("GetOutput(2) gap").
        if (index >= ports.size()) return E_INVALIDARG_HR;
        if (ports[index].peer == 0) return kMF_E_NOT_FOUND;
        peer = ports[index].peer;
        peer_index = ports[index].peer_index;
        (void)m_rt.table.add_ref(peer);
    }
    if (m.write_ptr(node_out, peer).is_err()) {
        (void)m_rt.release(m, peer);
        return E_POINTER_HR;
    }
    return m.write_u32(index_out, peer_index).is_ok() ? S_OK_HR : E_POINTER_HR;
}

u32 MfTopologyNodeObject::set_pref(Marshaler& m, bool output) {
    const mfx::Args a(m, "pdp");
    const u32 index = a.d(1);
    const GuestAddr type = a.p(2);
    // Recorded: an output node has no output pref types and a source node
    // no input pref types (E_NOTIMPL); a tee has one input pref type, index
    // 0 ("SetInputPrefType(1) tee -> c00d36bd"), which does not add an
    // input port ("tee after pref types inputs -> 0").
    if (output && m_type == static_cast<u32>(MfNodeType::Output)) return E_NOTIMPL_HR;
    if (!output && m_type == static_cast<u32>(MfNodeType::SourceStream)) return E_NOTIMPL_HR;
    const bool tee_input = !output && m_type == static_cast<u32>(MfNodeType::Tee);
    if (tee_input && index != 0) return kMF_E_INVALIDTYPE;
    m_rt.add_ref(m, type);
    GuestAddr old = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(m_state.graph);
        if (tee_input) {
            old = m_tee_input_pref;
            m_tee_input_pref = type;
        } else {
            auto& ports = output ? m_outputs : m_inputs;
            // Recorded: setting pref type N grows the port count to N + 1
            // ("after SetOutputPrefType(3) source node outputs -> 4").
            if (ports.size() <= index) ports.resize(index + 1);
            old = ports[index].pref;
            ports[index].pref = type;
        }
    }
    (void)m_rt.release(m, old);
    return S_OK_HR;
}

u32 MfTopologyNodeObject::get_pref(Marshaler& m, bool output) {
    const mfx::Args a(m, "pdp");
    const u32 index = a.d(1);
    const GuestAddr out = a.p(2);
    if (output && m_type == static_cast<u32>(MfNodeType::Output)) return E_NOTIMPL_HR;
    if (!output && m_type == static_cast<u32>(MfNodeType::SourceStream)) return E_NOTIMPL_HR;  // recorded
    if (out == 0) return E_POINTER_HR;  // recorded "GetOutputPrefType(0, NULL) -> 80004003"
    GuestAddr t = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(m_state.graph);
        if (!output && m_type == static_cast<u32>(MfNodeType::Tee)) {
            // The tee's single input pref type; another index is refused as
            // SetInputPrefType refuses it.
            if (index != 0) return kMF_E_INVALIDTYPE;
            t = m_tee_input_pref;
        } else {
            const auto& ports = output ? m_outputs : m_inputs;
            // Recorded: past the port count E_INVALIDARG ("GetOutputPrefType(9)
            // source"), an unset port E_FAIL ("... between", "... after NULL").
            if (index >= ports.size()) return E_INVALIDARG_HR;
            t = ports[index].pref;
        }
        if (t == 0) return E_FAIL_HR;
        m_rt.add_ref(m, t);
    }
    if (m.write_ptr(out, t).is_err()) {
        (void)m_rt.release(m, t);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u64 MfTopologyNodeObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    if (slot < 33) return attrs.dispatch(slot, m);
    return call_node(slot, m);
}

u64 MfTopologyNodeObject::call_node(u32 slot, Marshaler& m) {
    switch (slot) {
        case 33: { // SetObject(IUnknown*)
            host_set_object(m, m.arg_ptr(1));
            return S_OK_HR;
        }
        case 34: { // GetObject(IUnknown**)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;  // recorded "GetObject(NULL) -> 80004003"
            GuestAddr o = 0;
            {
                std::lock_guard<std::recursive_mutex> lock(m_state.graph);
                o = m_object;
                // Recorded "GetObject empty -> 80004005 null": *ppObject is
                // set to NULL (the probe pre-filled it).
                if (o == 0) {
                    (void)m.write_ptr(out, 0);
                    return E_FAIL_HR;
                }
                m_rt.add_ref(m, o);
            }
            if (m.write_ptr(out, o).is_err()) {
                (void)m_rt.release(m, o);
                return E_POINTER_HR;
            }
            return S_OK_HR;
        }
        case 35: // GetNodeType(MF_TOPOLOGY_TYPE*)
            return m.write_u32(m.arg_ptr(1), m_type).is_ok() ? S_OK_HR : E_POINTER_HR;
        case 36: { // GetTopoNodeID(TOPOID*)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;  // recorded "GetTopoNodeID(NULL) -> 80004003"
            return m.write_u64(out, id()).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 37: { // SetTopoNodeID(TOPOID)
            // Recorded: any id is accepted, a duplicate included; AddNode
            // checks ("AddNode node with duplicate id -> 80070057").
            const mfx::Args a(m, "pq");
            std::lock_guard<std::recursive_mutex> lock(m_state.graph);
            m_id = a.q(1);
            return S_OK_HR;
        }
        case 38: // GetInputCount(DWORD*)
        case 39: { // GetOutputCount(DWORD*)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;
            u32 n = 0;
            {
                std::lock_guard<std::recursive_mutex> lock(m_state.graph);
                n = static_cast<u32>(slot == 38 ? m_inputs.size() : m_outputs.size());
            }
            return m.write_u32(out, n).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 40: { // ConnectOutput(DWORD, IMFTopologyNode*, DWORD)
            const mfx::Args a(m, "pdpd");
            if (m_type == static_cast<u32>(MfNodeType::Output)) return E_FAIL_HR;
            const GuestAddr down = a.p(2);
            if (down == 0) return S_OK_HR;
            auto node = m_rt.table.find_as<MfTopologyNodeObject>(down);
            if (!node) return foreign_refused("IMFTopologyNode::ConnectOutput");
            return host_connect(m, a.d(1), node, a.d(3));
        }
        case 41: { // DisconnectOutput(DWORD)
            const u32 index = static_cast<u32>(m.arg(1));
            std::vector<GuestAddr> drop;
            {
                std::lock_guard<std::recursive_mutex> lock(m_state.graph);
                // Recorded: "DisconnectOutput(out of range 9) -> 80070057",
                // "DisconnectOutput(unconnected 3) -> c00d36d5".
                if (index >= m_outputs.size()) return E_INVALIDARG_HR;
                if (m_outputs[index].peer == 0) return kMF_E_NOT_FOUND;
                unlink_locked(true, index, drop);
            }
            release_all(m, drop);
            return S_OK_HR;
        }
        case 42: return get_link(m, false);  // GetInput(DWORD, IMFTopologyNode**, DWORD*)
        case 43: return get_link(m, true);   // GetOutput(DWORD, IMFTopologyNode**, DWORD*)
        case 44: return set_pref(m, true);   // SetOutputPrefType(DWORD, IMFMediaType*)
        case 45: return get_pref(m, true);   // GetOutputPrefType(DWORD, IMFMediaType**)
        case 46: return set_pref(m, false);  // SetInputPrefType(DWORD, IMFMediaType*)
        case 47: return get_pref(m, false);  // GetInputPrefType(DWORD, IMFMediaType**)
        case 48: { // CloneFrom(IMFTopologyNode*)
            const GuestAddr from = m.arg_ptr(1);
            if (from == 0) return E_POINTER_HR;  // recorded "CloneFrom(NULL) -> 80004003"
            auto node = m_rt.table.find_as<MfTopologyNodeObject>(from);
            if (!node) return foreign_refused("IMFTopologyNode::CloneFrom");
            return host_clone_from(m, *node);
        }
        default:
            return E_NOTIMPL_HR;
    }
}

// ---------------------------------------------------------------------------
// IMFTopology
// ---------------------------------------------------------------------------

std::optional<MfIface> MfTopologyObject::query(const MfGuid& iid) const {
    // Recorded (== Topology objects "topology QI ..."): IMFAttributes and
    // IMFTopology only.
    if (iid == MfObjectTable::iid(MfIface::Topology) || iid == MfObjectTable::iid(MfIface::Attributes)) {
        return MfIface::Topology;
    }
    return std::nullopt;
}

u64 MfTopologyObject::id() const {
    std::lock_guard<std::recursive_mutex> lock(m_state.graph);
    return m_id;
}

std::vector<GuestAddr> MfTopologyObject::node_cells() const {
    std::lock_guard<std::recursive_mutex> lock(m_state.graph);
    return m_nodes;
}

std::vector<std::shared_ptr<MfTopologyNodeObject>> MfTopologyObject::nodes() const {
    std::vector<std::shared_ptr<MfTopologyNodeObject>> out;
    for (GuestAddr c : node_cells()) {
        if (auto n = m_rt.table.find_as<MfTopologyNodeObject>(c)) out.push_back(std::move(n));
    }
    return out;
}

std::shared_ptr<MfTopologyNodeObject> MfTopologyObject::node_by_id(u64 id) const {
    for (auto& n : nodes()) {
        if (n->id() == id) return n;
    }
    return nullptr;
}

u32 MfTopologyObject::host_add(Marshaler& m, GuestAddr node_cell) {
    (void)m;
    auto node = m_rt.table.find_as<MfTopologyNodeObject>(node_cell);
    if (!node) return foreign_refused("IMFTopology::AddNode");
    const GuestAddr cell = m_rt.table.primary_cell(*node);
    std::lock_guard<std::recursive_mutex> lock(m_state.graph);
    const u64 id = node->id();
    for (GuestAddr c : m_nodes) {
        auto other = m_rt.table.find_as<MfTopologyNodeObject>(c);
        // Recorded: "AddNode out again -> 80070057", "AddNode node with
        // duplicate id -> 80070057".
        if (!other || other == node || other->id() == id) return E_INVALIDARG_HR;
    }
    (void)m_rt.table.add_ref(cell);
    m_nodes.push_back(cell);
    return S_OK_HR;
}

void MfTopologyObject::host_clear(Marshaler& m) {
    // Recorded: Clear drops every node and disconnects it ("connected pair
    // refcount after Clear -> 1", "... GetOutput after Clear -> c00d36d5");
    // the attributes and the TOPOID stay ("attributes after Clear -> 1",
    // "topology id after Clear: same").
    std::vector<GuestAddr> drop;
    {
        std::lock_guard<std::recursive_mutex> lock(m_state.graph);
        drop.swap(m_nodes);
    }
    for (GuestAddr c : drop) {
        if (auto n = m_rt.table.find_as<MfTopologyNodeObject>(c)) n->host_disconnect_all(m);
    }
    for (GuestAddr c : drop) (void)m_rt.release(m, c);
}

u32 MfTopologyObject::host_clone_from(Marshaler& m, const MfTopologyObject& from) {
    if (&from == this) return S_OK_HR;
    // Recorded (== Topology clone): the clone replaces the target's nodes
    // ("clone of clone node count -> 6") and attributes ("... old attribute
    // kept -> c00d36e6"), takes the source's TOPOID ("clone topology id:
    // same"), and has new nodes ("node other") with the same ids, objects,
    // pref types, attributes and connections.
    host_clear(m);
    attrs.assign(m, from.attrs.items());
    {
        std::lock_guard<std::recursive_mutex> lock(m_state.graph);
        m_id = from.id();
    }
    const auto src = from.nodes();
    std::vector<std::shared_ptr<MfTopologyNodeObject>> clones;
    for (const auto& n : src) {
        auto c = std::make_shared<MfTopologyNodeObject>(m_rt, m_state, n->type(), n->id());
        const GuestAddr cell = m_rt.table.create(m, c, MfIface::TopologyNode);
        if (cell == 0) {
            c->on_final_release(m);
            return E_OUTOFMEMORY_HR;
        }
        (void)c->host_clone_from(m, *n);
        {
            std::lock_guard<std::recursive_mutex> lock(m_state.graph);
            m_nodes.push_back(cell);  // the creation reference is the topology's
        }
        clones.push_back(std::move(c));
    }
    for (usize i = 0; i < src.size(); ++i) {
        const auto outs = src[i]->outputs();
        for (u32 k = 0; k < outs.size(); ++k) {
            if (outs[k].peer == 0) continue;
            auto peer = m_rt.table.find_as<MfTopologyNodeObject>(outs[k].peer);
            const auto it = std::find(src.begin(), src.end(), peer);
            if (it == src.end()) continue;  // downstream outside the topology
            (void)clones[i]->host_connect(m, k, clones[static_cast<usize>(it - src.begin())], outs[k].peer_index);
        }
    }
    return S_OK_HR;
}

void MfTopologyObject::on_final_release(Marshaler& m) {
    // Recorded "connected pair ... after topology release": as Clear.
    host_clear(m);
    MfAttributeObject::on_final_release(m);
}

u32 MfTopologyObject::node_collection(Marshaler& m, MfNodeType type, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;  // recorded "GetSourceNodeCollection(NULL) -> 80004003"
    auto coll = std::make_shared<MfCollectionObject>(m_rt);
    const GuestAddr cell = m_rt.table.create(m, coll, MfIface::Collection);
    if (cell == 0) return E_OUTOFMEMORY_HR;
    // Recorded: insertion order ("two outputs GetOutputNodeCollection [0]
    // -> node2").
    for (const auto& n : nodes()) {
        if (n->type() == static_cast<u32>(type)) coll->append(m, m_rt.table.primary_cell(*n));
    }
    if (m.write_ptr(out, cell).is_err()) {
        (void)m_rt.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u64 MfTopologyObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    if (slot < 33) return attrs.dispatch(slot, m);
    switch (slot) {
        case 33: { // GetTopologyID(TOPOID*)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;  // recorded "GetTopologyID(NULL) -> 80004003"
            return m.write_u64(out, id()).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 34: { // AddNode(IMFTopologyNode*)
            const GuestAddr node = m.arg_ptr(1);
            if (node == 0) return E_POINTER_HR;  // recorded "AddNode(NULL) -> 80004003"
            return host_add(m, node);
        }
        case 35: { // RemoveNode(IMFTopologyNode*)
            const GuestAddr node = m.arg_ptr(1);
            if (node == 0) return E_POINTER_HR;  // recorded "RemoveNode(NULL) -> 80004003"
            auto n = m_rt.table.find_as<MfTopologyNodeObject>(node);
            GuestAddr cell = 0;
            {
                std::lock_guard<std::recursive_mutex> lock(m_state.graph);
                const GuestAddr want = n ? m_rt.table.primary_cell(*n) : 0;
                const auto it = std::find(m_nodes.begin(), m_nodes.end(), want);
                // Recorded "RemoveNode(absent) -> 80070057".
                if (want == 0 || it == m_nodes.end()) return E_INVALIDARG_HR;
                cell = *it;
                m_nodes.erase(it);
            }
            // Recorded: the removed node is disconnected ("upstream GetOutput
            // after RemoveNode(downstream) -> c00d36d5", "refcount after
            // RemoveNode -> 1").
            n->host_disconnect_all(m);
            (void)m_rt.release(m, cell);
            return S_OK_HR;
        }
        case 36: { // GetNodeCount(WORD*)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;  // recorded "GetNodeCount(NULL) -> 80004003"
            return m.write_u16(out, static_cast<u16>(node_cells().size())).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 37: { // GetNode(WORD, IMFTopologyNode**)
            const u32 index = static_cast<u32>(m.arg(1)) & 0xFFFFu;
            const GuestAddr out = m.arg_ptr(2);
            if (out == 0) return E_POINTER_HR;  // recorded "GetNode(0, NULL) -> 80004003"
            GuestAddr cell = 0;
            {
                std::lock_guard<std::recursive_mutex> lock(m_state.graph);
                // Recorded "GetNode(count) -> c00d36bf".
                if (index >= m_nodes.size()) return kMF_E_INVALIDINDEX;
                cell = m_nodes[index];
                (void)m_rt.table.add_ref(cell);
            }
            if (m.write_ptr(out, cell).is_err()) {
                (void)m_rt.release(m, cell);
                return E_POINTER_HR;
            }
            return S_OK_HR;
        }
        case 38: // Clear()
            host_clear(m);
            return S_OK_HR;
        case 39: { // CloneFrom(IMFTopology*)
            const GuestAddr from = m.arg_ptr(1);
            if (from == 0) return E_POINTER_HR;  // recorded "CloneFrom(NULL) -> 80004003"
            auto t = m_rt.table.find_as<MfTopologyObject>(from);
            if (!t) return foreign_refused("IMFTopology::CloneFrom");
            return host_clone_from(m, *t);
        }
        case 40: { // GetNodeByID(TOPOID, IMFTopologyNode**)
            const mfx::Args a(m, "pqp");
            const GuestAddr out = a.p(2);
            if (out == 0) return E_POINTER_HR;
            auto n = node_by_id(a.q(1));
            // Recorded "GetNodeByID(absent) -> c00d36d5".
            if (!n) return kMF_E_NOT_FOUND;
            const GuestAddr cell = m_rt.table.primary_cell(*n);
            (void)m_rt.table.add_ref(cell);
            if (m.write_ptr(out, cell).is_err()) {
                (void)m_rt.release(m, cell);
                return E_POINTER_HR;
            }
            return S_OK_HR;
        }
        case 41: return node_collection(m, MfNodeType::SourceStream, m.arg_ptr(1));  // GetSourceNodeCollection
        case 42: return node_collection(m, MfNodeType::Output, m.arg_ptr(1));        // GetOutputNodeCollection
        default:
            return E_NOTIMPL_HR;
    }
}

// ---------------------------------------------------------------------------
// MfTopologyView
// ---------------------------------------------------------------------------

namespace {

/// One out-pointer call on any interface: @p args after `this` are given,
/// the out pointer is appended. Returns the HRESULT and the pointer written.
u32 call_out_ptr(MfRuntime& rt, Marshaler& m, GuestAddr self, u32 slot, std::vector<u64> args, GuestAddr& out) {
    out = 0;
    const GuestAddr stage = rt.task_alloc(8);
    if (stage == 0) return E_OUTOFMEMORY_HR;
    (void)m.write_u64(stage, 0);
    std::vector<u64> all{self};
    all.insert(all.end(), args.begin(), args.end());
    all.push_back(stage);
    const u32 hr = rt.call(m, self, slot, all.data(), all.size());
    out = static_cast<GuestAddr>(m.read_ptr(stage).value_or(0));
    rt.task_free(stage);
    if (failed(hr) && out != 0) {
        (void)rt.release(m, out);
        out = 0;
    }
    return hr;
}

u32 call_out_u32(MfRuntime& rt, Marshaler& m, GuestAddr self, u32 slot, u32& out) {
    const GuestAddr stage = rt.task_alloc(8);
    if (stage == 0) return E_OUTOFMEMORY_HR;
    (void)m.write_u64(stage, 0);
    const u64 args[2] = {self, stage};
    const u32 hr = rt.call(m, self, slot, args, 2);
    out = m.read_u32(stage).value_or(0);
    rt.task_free(stage);
    return hr;
}

u32 call_out_u64(MfRuntime& rt, Marshaler& m, GuestAddr self, u32 slot, u64& out) {
    const GuestAddr stage = rt.task_alloc(8);
    if (stage == 0) return E_OUTOFMEMORY_HR;
    (void)m.write_u64(stage, 0);
    const u64 args[2] = {self, stage};
    const u32 hr = rt.call(m, self, slot, args, 2);
    out = m.read_u64(stage).value_or(0);
    rt.task_free(stage);
    return hr;
}

/// GetInput / GetOutput(index, &node, &port) on any node.
u32 call_link(MfRuntime& rt, Marshaler& m, GuestAddr node, u32 slot, u32 index, GuestAddr& peer, u32& port) {
    peer = 0;
    port = 0;
    const GuestAddr stage = rt.task_alloc(16);
    if (stage == 0) return E_OUTOFMEMORY_HR;
    (void)m.write_u64(stage, 0);
    (void)m.write_u64(stage + 8, 0);
    const u64 args[4] = {node, index, stage, stage + 8};
    const u32 hr = rt.call(m, node, slot, args, 4);
    peer = static_cast<GuestAddr>(m.read_ptr(stage).value_or(0));
    port = m.read_u32(stage + 8).value_or(0);
    rt.task_free(stage);
    if (failed(hr) && peer != 0) {
        (void)rt.release(m, peer);
        peer = 0;
    }
    return hr;
}

} // namespace

void MfTopologyView::release(MfRuntime& rt, Marshaler& m) {
    for (auto& n : nodes) {
        (void)rt.release(m, n.object);
        for (GuestAddr p : n.input_prefs) (void)rt.release(m, p);
        for (GuestAddr p : n.output_prefs) (void)rt.release(m, p);
        (void)rt.release(m, n.cell);
    }
    nodes.clear();
    attributes.clear();
    id = 0;
}

u32 mf_read_topology(MfRuntime& rt, Marshaler& m, GuestAddr topology, MfTopologyView& out) {
    out = MfTopologyView{};
    if (topology == 0) return E_POINTER_HR;
    // IMFTopology / IMFTopologyNode slots (mf_vtable_table.inc).
    constexpr u32 kGetTopologyID = 33, kGetNodeCount = 36, kGetNode = 37;
    constexpr u32 kGetObject = 34, kGetNodeType = 35, kGetTopoNodeID = 36, kGetInputCount = 38,
                  kGetOutputCount = 39, kGetInput = 42, kGetOutput = 43, kGetOutputPrefType = 45,
                  kGetInputPrefType = 47;
    const auto fail = [&](u32 hr) {
        out.release(rt, m);
        return hr;
    };
    u32 hr = call_out_u64(rt, m, topology, kGetTopologyID, out.id);
    if (failed(hr)) return fail(hr);
    auto items = MfAttributeStore::read_any(rt, m, topology, hr);
    if (!items) return fail(hr);
    out.attributes = std::move(*items);
    u32 count = 0;
    {
        // GetNodeCount writes a WORD.
        const GuestAddr stage = rt.task_alloc(8);
        if (stage == 0) return fail(E_OUTOFMEMORY_HR);
        (void)m.write_u64(stage, 0);
        const u64 args[2] = {topology, stage};
        hr = rt.call(m, topology, kGetNodeCount, args, 2);
        count = m.read_u16(stage).value_or(0);
        rt.task_free(stage);
        if (failed(hr)) return fail(hr);
    }
    // Pass 1: each node's scalars, object, pref types and attributes.
    struct Raw {
        std::vector<std::pair<GuestAddr, u32>> in, out;
    };
    std::vector<Raw> raw;
    const auto drop_raw = [&] {
        for (auto& r : raw) {
            for (auto& l : r.in) (void)rt.release(m, l.first);
            for (auto& l : r.out) (void)rt.release(m, l.first);
        }
        raw.clear();
    };
    for (u32 i = 0; i < count; ++i) {
        MfNodeView v;
        hr = call_out_ptr(rt, m, topology, kGetNode, {i}, v.cell);
        if (failed(hr)) { drop_raw(); return fail(hr); }
        out.nodes.push_back(v);
        raw.emplace_back();
        MfNodeView& n = out.nodes.back();
        Raw& r = raw.back();
        if (failed(hr = call_out_u32(rt, m, n.cell, kGetNodeType, n.type)) ||
            failed(hr = call_out_u64(rt, m, n.cell, kGetTopoNodeID, n.id))) {
            drop_raw();
            return fail(hr);
        }
        // GetObject fails when the node holds none (recorded E_FAIL).
        (void)call_out_ptr(rt, m, n.cell, kGetObject, {}, n.object);
        u32 ins = 0, outs = 0;
        if (failed(hr = call_out_u32(rt, m, n.cell, kGetInputCount, ins)) ||
            failed(hr = call_out_u32(rt, m, n.cell, kGetOutputCount, outs))) {
            drop_raw();
            return fail(hr);
        }
        for (u32 k = 0; k < ins; ++k) {
            GuestAddr peer = 0, pref = 0;
            u32 port = 0;
            (void)call_link(rt, m, n.cell, kGetInput, k, peer, port);
            r.in.emplace_back(peer, port);
            (void)call_out_ptr(rt, m, n.cell, kGetInputPrefType, {k}, pref);
            n.input_prefs.push_back(pref);
        }
        for (u32 k = 0; k < outs; ++k) {
            GuestAddr peer = 0, pref = 0;
            u32 port = 0;
            (void)call_link(rt, m, n.cell, kGetOutput, k, peer, port);
            r.out.emplace_back(peer, port);
            (void)call_out_ptr(rt, m, n.cell, kGetOutputPrefType, {k}, pref);
            n.output_prefs.push_back(pref);
        }
        // A tee's input pref type adds no input port (recorded): read
        // index 0 whatever the count.
        if (n.type == static_cast<u32>(MfNodeType::Tee) && ins == 0) {
            GuestAddr pref = 0;
            (void)call_out_ptr(rt, m, n.cell, kGetInputPrefType, {0u}, pref);
            if (pref != 0) n.input_prefs.push_back(pref);
        }
        auto attrs = MfAttributeStore::read_any(rt, m, n.cell, hr);
        if (!attrs) { drop_raw(); return fail(hr); }
        n.attributes = std::move(*attrs);
    }
    // Pass 2: links by node identity (the cell GetNode handed out), else by
    // TOPOID for an implementation that hands out another pointer.
    const auto index_of = [&](GuestAddr peer) -> i32 {
        if (peer == 0) return -1;
        for (usize j = 0; j < out.nodes.size(); ++j) {
            if (out.nodes[j].cell == peer) return static_cast<i32>(j);
        }
        u64 pid = 0;
        if (failed(call_out_u64(rt, m, peer, kGetTopoNodeID, pid))) return -1;
        for (usize j = 0; j < out.nodes.size(); ++j) {
            if (out.nodes[j].id == pid) return static_cast<i32>(j);
        }
        return -1;
    };
    for (usize i = 0; i < raw.size(); ++i) {
        for (const auto& [peer, port] : raw[i].in) out.nodes[i].inputs.push_back({index_of(peer), port});
        for (const auto& [peer, port] : raw[i].out) out.nodes[i].outputs.push_back({index_of(peer), port});
    }
    drop_raw();
    return S_OK_HR;
}

// ---------------------------------------------------------------------------
// Exports
// ---------------------------------------------------------------------------

u32 mf_create_topology(MfPlatManager& mgr, Marshaler& m, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;  // recorded "MFCreateTopology(NULL) -> 80004003"
    MfRuntime& rt = mgr.runtime();
    MfSessionState& st = mgr.session_state();
    // Recorded: topology ids count +1 with a zero high dword.
    auto t = std::make_shared<MfTopologyObject>(rt, st, st.next_topology_id.fetch_add(1));
    const GuestAddr cell = rt.table.create(m, t, MfIface::Topology);
    if (cell == 0) return E_OUTOFMEMORY_HR;
    if (m.write_ptr(out, cell).is_err()) {
        (void)rt.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 mf_create_topology_node(MfPlatManager& mgr, Marshaler& m, u32 type, GuestAddr out) {
    // Recorded: "MFCreateTopologyNode(4) -> 80070057", "(out, NULL) -> 80004003".
    if (type > static_cast<u32>(MfNodeType::Tee)) return E_INVALIDARG_HR;
    if (out == 0) return E_POINTER_HR;
    MfRuntime& rt = mgr.runtime();
    MfSessionState& st = mgr.session_state();
    // Recorded: node ids count +1 from their own counter, the process id in
    // the high dword ("node id high: pid").
    const u32 pid = rt.services.process_id ? rt.services.process_id() : 0u;
    const u64 id = (static_cast<u64>(pid) << 32) | st.next_node_id.fetch_add(1);
    auto n = std::make_shared<MfTopologyNodeObject>(rt, st, type, id);
    const GuestAddr cell = rt.table.create(m, n, MfIface::TopologyNode);
    if (cell == 0) return E_OUTOFMEMORY_HR;
    if (m.write_ptr(out, cell).is_err()) {
        (void)rt.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 mf_get_topo_node_current_type(MfPlatManager& mgr, Marshaler& m, GuestAddr node, u32 stream, u32 output,
                                  GuestAddr out) {
    // Rules from the == Topology nodes "MFGetTopoNodeCurrentType ..." and
    // "current type ..." rows (Learn only says the node must be resolved).
    MfRuntime& rt = mgr.runtime();
    if (node == 0 || out == 0) return E_POINTER_HR;  // recorded "(NULL node) -> 80004003"
    const bool want_output = output != 0;
    const auto write_type = [&](GuestAddr t) -> u32 {
        if (m.write_ptr(out, t).is_err()) {
            (void)rt.release(m, t);
            return E_POINTER_HR;
        }
        return S_OK_HR;
    };
    const auto query = [&](GuestAddr punk, const MfGuid& iid, GuestAddr& got) -> u32 {
        got = 0;
        const GuestAddr riid = rt.task_alloc(24);
        if (riid == 0) return E_OUTOFMEMORY_HR;
        (void)MfAttributeStore::write_guid(m, riid, iid);
        (void)m.write_u64(riid + 16, 0);
        const u32 hr = rt.query(m, punk, riid, riid + 16);
        got = static_cast<GuestAddr>(m.read_ptr(riid + 16).value_or(0));
        rt.task_free(riid);
        if (failed(hr)) got = 0;
        return hr;
    };
    u32 type = 0;
    u32 hr = call_out_u32(rt, m, node, 35, type);  // GetNodeType
    if (failed(hr)) return hr;
    switch (static_cast<MfNodeType>(type)) {
        case MfNodeType::SourceStream: {
            // Recorded: a source node has only output 0 ("connected source
            // output 1", "... input 0" -> c00d36b3); its type is the current
            // type of MF_TOPONODE_STREAM_DESCRIPTOR ("no SD" -> c00d36e6,
            // "not a descriptor" -> 80004002, "SD without current" -> c00d36b6).
            if (!want_output || stream != 0) return kMF_E_INVALIDSTREAMNUMBER;
            GuestAddr sd_unk = 0;
            if (auto self = rt.table.find_as<MfTopologyNodeObject>(node)) {
                auto item = self->attrs.get(MF_TOPONODE_STREAM_DESCRIPTOR);
                if (!item) return kMF_E_ATTRIBUTENOTFOUND;
                if (item->vt != kVtUnknown) return kMF_E_INVALIDTYPE;
                sd_unk = item->punk;
                rt.add_ref(m, sd_unk);
            } else {
                // A guest node: GetUnknown(MF_TOPONODE_STREAM_DESCRIPTOR, IUnknown).
                const GuestAddr key = rt.task_alloc(32);
                if (key == 0) return E_OUTOFMEMORY_HR;
                (void)MfAttributeStore::write_guid(m, key, MF_TOPONODE_STREAM_DESCRIPTOR);
                (void)MfAttributeStore::write_guid(m, key + 16, kIID_IUnknown);
                hr = call_out_ptr(rt, m, node, 17, {key, key + 16}, sd_unk);
                rt.task_free(key);
                if (failed(hr)) return hr;
            }
            GuestAddr sd = 0;
            hr = query(sd_unk, IID_IMFStreamDescriptor, sd);
            (void)rt.release(m, sd_unk);
            if (failed(hr)) return hr;
            GuestAddr handler = 0;
            hr = call_out_ptr(rt, m, sd, 34, {}, handler);  // GetMediaTypeHandler
            (void)rt.release(m, sd);
            if (failed(hr)) return hr;
            GuestAddr t = 0;
            hr = call_out_ptr(rt, m, handler, 7, {}, t);  // GetCurrentMediaType
            (void)rt.release(m, handler);
            return failed(hr) ? hr : write_type(t);
        }
        case MfNodeType::Output: {
            // Recorded: only input 0 ("... output", "input 1", "input 5" ->
            // c00d36b3); no object E_FAIL; an object that is not a stream
            // sink E_NOINTERFACE; else its handler's current type (the same
            // object).
            if (want_output || stream != 0) return kMF_E_INVALIDSTREAMNUMBER;
            GuestAddr obj = 0;
            if (failed(call_out_ptr(rt, m, node, 34, {}, obj)) || obj == 0) return E_FAIL_HR;
            GuestAddr sink = 0;
            hr = query(obj, IID_IMFStreamSink, sink);
            (void)rt.release(m, obj);
            if (failed(hr)) return hr;
            GuestAddr handler = 0;
            hr = call_out_ptr(rt, m, sink, 9, {}, handler);  // IMFStreamSink::GetMediaTypeHandler
            (void)rt.release(m, sink);
            if (failed(hr)) return hr;
            GuestAddr t = 0;
            hr = call_out_ptr(rt, m, handler, 7, {}, t);
            (void)rt.release(m, handler);
            return failed(hr) ? hr : write_type(t);
        }
        case MfNodeType::Transform: {
            // Recorded: no object E_FAIL, a non-MFT E_NOINTERFACE, else the
            // MFT's Get{Input,Output}CurrentType(stream) result (its own
            // errors: c00d6d60 no type, c00d36b3 bad stream).
            GuestAddr obj = 0;
            if (failed(call_out_ptr(rt, m, node, 34, {}, obj)) || obj == 0) return E_FAIL_HR;
            GuestAddr mft = 0;
            hr = query(obj, IID_IMFTransform, mft);
            (void)rt.release(m, obj);
            if (failed(hr)) return hr;
            GuestAddr t = 0;
            hr = call_out_ptr(rt, m, mft, want_output ? 18u : 17u, {stream}, t);
            (void)rt.release(m, mft);
            return failed(hr) ? hr : write_type(t);
        }
        case MfNodeType::Tee: {
            // Recorded: the direction does not matter; the input pref type
            // of that index, else the output pref type of that index, else
            // E_INVALIDARG ("fresh tee", "tee fed by source" -> 80070057;
            // "tee input 1 with output pref 1" -> the output pref type).
            GuestAddr t = 0;
            if (auto self = rt.table.find_as<MfTopologyNodeObject>(node)) {
                t = stream == 0 ? self->tee_input_pref() : 0;
                if (t == 0) t = self->pref_type(true, stream);
                if (t == 0) return E_INVALIDARG_HR;
                rt.add_ref(m, t);
            } else {
                if (stream != 0 || failed(call_out_ptr(rt, m, node, 47, {stream}, t)) || t == 0) {
                    if (failed(call_out_ptr(rt, m, node, 45, {stream}, t)) || t == 0) return E_INVALIDARG_HR;
                }
            }
            return write_type(t);
        }
    }
    return E_INVALIDARG_HR;
}

} // namespace vitreo::winapi::mf
