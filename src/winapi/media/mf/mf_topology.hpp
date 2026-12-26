// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_topology.hpp
/// @brief mf.dll topologies: IMFTopology, IMFTopologyNode, MFCreateTopology,
/// MFCreateTopologyNode, MFGetTopoNodeCurrentType, and MfTopologyView, the
/// host snapshot the topology loader and the Media Session read a topology
/// through (Vitreo's or a guest-implemented one, through its vtable).
///
/// Contract sources: Learn IMFTopology::* and IMFTopologyNode::* (each
/// method page), "About Topologies", MFCreateTopology, MFCreateTopologyNode,
/// MFGetTopoNodeCurrentType; mfidl.h for the vtables, TOPOID and
/// MF_TOPOLOGY_TYPE; and for what Learn leaves open the winoracle recording
/// mf_m6_session_probe{64,32}.expected sections == Topology objects,
/// == Topology nodes and == Topology clone:
///  - TOPOIDs: topologies count +1 from a process counter with a zero high
///    dword; nodes count +1 from their own counter with the process id in
///    the high dword.
///  - A connection holds a reference on both nodes; RemoveNode, Clear and
///    the topology's final release disconnect the nodes they drop (their
///    port counts stay); a loop of nodes outside a topology keeps itself
///    alive, as on Windows.
///  - Port counts never shrink: they grow with ConnectOutput and with the
///    pref types (a tee's input pref type excepted).
///  - Error codes per method in mf_topology.cpp, each citing its row.
///

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mf {

/// Process-wide topology state (MfPlatManager::session_state()): the TOPOID
/// counters and the lock every connection change takes (a link touches two
/// nodes).
struct MfSessionState {
    std::atomic<u64> next_topology_id{1};
    std::atomic<u32> next_node_id{1};
    std::recursive_mutex graph;
    /// dxva2.dll's process reset token (DXVA2CreateDirect3DDeviceManager9,
    /// recorded "DXVA2 second manager token: same"), 0 until first use.
    std::atomic<u32> dxva2_token{0};
};

/// MF_TOPOLOGY_TYPE (mfidl.h).
enum class MfNodeType : u32 { Output = 0, SourceStream = 1, Transform = 2, Tee = 3 };

class MfTopologyNodeObject final : public MfAttributeObject {
public:
    static constexpr MfKind kKind = MfKind::TopologyNode;
    MfTopologyNodeObject(MfRuntime& rt, MfSessionState& st, u32 type, u64 id)
        : MfAttributeObject(rt), m_state(st), m_type(type), m_id(id) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfAttributeObject::is_kind(k); }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    /// One port: the peer node's cell (one reference held) and its port
    /// index, and the port's preferred media type (one reference held).
    struct Port {
        GuestAddr peer{0};
        u32 peer_index{0};
        GuestAddr pref{0};
    };

    [[nodiscard]] u32 type() const { return m_type; }
    [[nodiscard]] u64 id() const;
    [[nodiscard]] GuestAddr object() const;  // no reference added
    [[nodiscard]] std::vector<Port> inputs() const;
    [[nodiscard]] std::vector<Port> outputs() const;
    [[nodiscard]] GuestAddr pref_type(bool output, u32 index) const;  // no reference added
    [[nodiscard]] GuestAddr tee_input_pref() const;

    /// Host forms of the vtable methods (the loader and the session).
    void host_set_object(Marshaler& m, GuestAddr punk);
    [[nodiscard]] u32 host_connect(Marshaler& m, u32 out, const std::shared_ptr<MfTopologyNodeObject>& down, u32 in);
    /// Drops every link of this node (both directions); counts stay.
    void host_disconnect_all(Marshaler& m);
    /// IMFTopologyNode::CloneFrom from another Vitreo node of the same type.
    [[nodiscard]] u32 host_clone_from(Marshaler& m, const MfTopologyNodeObject& from);

private:
    [[nodiscard]] u64 call_node(u32 slot, Marshaler& m);
    [[nodiscard]] u32 get_link(Marshaler& m, bool output);
    [[nodiscard]] u32 set_pref(Marshaler& m, bool output);
    [[nodiscard]] u32 get_pref(Marshaler& m, bool output);
    /// Unlinks one port under the graph lock; the references to drop are
    /// appended to @p drop (released by the caller after unlocking).
    void unlink_locked(bool output, u32 index, std::vector<GuestAddr>& drop);
    void release_all(Marshaler& m, const std::vector<GuestAddr>& drop);

    MfSessionState& m_state;
    const u32 m_type;
    // Guarded by m_state.graph.
    u64 m_id;
    GuestAddr m_object{0};
    std::vector<Port> m_inputs;
    std::vector<Port> m_outputs;
    GuestAddr m_tee_input_pref{0};
};

class MfTopologyObject final : public MfAttributeObject {
public:
    static constexpr MfKind kKind = MfKind::Topology;
    MfTopologyObject(MfRuntime& rt, MfSessionState& st, u64 id) : MfAttributeObject(rt), m_state(st), m_id(id) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfAttributeObject::is_kind(k); }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    [[nodiscard]] u64 id() const;
    /// The nodes' cells, insertion order (no references added).
    [[nodiscard]] std::vector<GuestAddr> node_cells() const;
    [[nodiscard]] std::vector<std::shared_ptr<MfTopologyNodeObject>> nodes() const;
    [[nodiscard]] std::shared_ptr<MfTopologyNodeObject> node_by_id(u64 id) const;
    /// AddNode from host code (the loader builds its output this way).
    [[nodiscard]] u32 host_add(Marshaler& m, GuestAddr node_cell);
    /// IMFTopology::CloneFrom (another Vitreo topology).
    [[nodiscard]] u32 host_clone_from(Marshaler& m, const MfTopologyObject& from);
    /// IMFTopology::Clear.
    void host_clear(Marshaler& m);

protected:
    [[nodiscard]] MfIface attribute_cell() const override { return MfIface::Topology; }

private:
    [[nodiscard]] u32 node_collection(Marshaler& m, MfNodeType type, GuestAddr out);

    MfSessionState& m_state;
    // Guarded by m_state.graph.
    u64 m_id;
    std::vector<GuestAddr> m_nodes;  // cells, one reference each
};

/// A topology read into host form, for Vitreo topologies and guest ones
/// alike (a guest IMFTopology / IMFTopologyNode is read through its vtable:
/// GetNodeCount / GetNode, GetNodeType, GetTopoNodeID, GetObject,
/// Get{Input,Output}Count, GetInput / GetOutput, Get{Input,Output}PrefType,
/// and the attributes through GetCount / GetItemByIndex).
struct MfNodeView {
    GuestAddr cell{0};     // one reference held
    u32 type{0};
    u64 id{0};
    GuestAddr object{0};   // one reference held, 0 when none
    struct Link {
        i32 node{-1};      // index into MfTopologyView::nodes, -1: not connected / outside
        u32 port{0};
    };
    std::vector<Link> inputs;
    std::vector<Link> outputs;
    std::vector<GuestAddr> input_prefs;   // one reference each, 0 when unset
    std::vector<GuestAddr> output_prefs;  // one reference each, 0 when unset
    std::vector<MfAttributeStore::Item> attributes;
};
struct MfTopologyView {
    u64 id{0};
    std::vector<MfNodeView> nodes;
    std::vector<MfAttributeStore::Item> attributes;
    /// Drops every reference the view holds.
    void release(MfRuntime& rt, Marshaler& m);
};
/// Reads @p topology (any IMFTopology cell). Returns the first failing
/// call's HRESULT (the view is released and empty then).
[[nodiscard]] u32 mf_read_topology(MfRuntime& rt, Marshaler& m, GuestAddr topology, MfTopologyView& out);

/// MFCreateTopology(IMFTopology**).
[[nodiscard]] u32 mf_create_topology(MfPlatManager& mgr, Marshaler& m, GuestAddr out);
/// MFCreateTopologyNode(MF_TOPOLOGY_TYPE, IMFTopologyNode**).
[[nodiscard]] u32 mf_create_topology_node(MfPlatManager& mgr, Marshaler& m, u32 type, GuestAddr out);
/// MFGetTopoNodeCurrentType(IMFTopologyNode*, DWORD dwStreamIndex, BOOL fOutput, IMFMediaType**).
[[nodiscard]] u32 mf_get_topo_node_current_type(MfPlatManager& mgr, Marshaler& m, GuestAddr node, u32 stream,
                                                u32 output, GuestAddr out);

} // namespace vitreo::winapi::mf
