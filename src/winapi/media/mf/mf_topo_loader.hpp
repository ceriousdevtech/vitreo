// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_topo_loader.hpp
/// @brief mf.dll's topology loader: IMFTopoLoader, MFCreateTopoLoader, and
/// the host form the Media Session resolves its topologies with.
///
/// Contract sources: Learn IMFTopoLoader::Load, "About Topologies",
/// "Creating Playback Topologies", "Topology Node Attributes",
/// MF_TOPONODE_CONNECT_METHOD, MF_TOPOLOGY_* attributes, "Supporting DXVA 2.0
/// in Media Foundation"; mferror.h for every code; and for every choice
/// Learn leaves open the winoracle recording mf_m6_session_probe{64,32}
/// sections == TopoLoader branches, == TopoLoader errors, == TopoLoader
/// attributes and == Session custom sink (the calls the loader makes on a
/// stream sink), plus mf_session_probe "IMFTopoLoader::Load ..." (M0). The
/// rules, each citing its rows, are in mf_topo_loader.cpp.
///

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mf {

class MfTopoLoaderObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::TopoLoader;
    explicit MfTopoLoaderObject(MfPlatManager& mgr) : m_mgr(mgr) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;

private:
    MfPlatManager& m_mgr;
};

/// IMFTopoLoader::Load from host code: resolves @p partial (any IMFTopology
/// cell) into a new full topology, one reference in @p full (0 on failure).
/// @p current (pCurrentTopo) may be 0.
[[nodiscard]] u32 mf_topo_load(MfPlatManager& mgr, Marshaler& m, GuestAddr partial, GuestAddr current, GuestAddr& full);

/// MFCreateTopoLoader(IMFTopoLoader**).
[[nodiscard]] u32 mf_create_topo_loader(MfPlatManager& mgr, Marshaler& m, GuestAddr out);

} // namespace vitreo::winapi::mf
