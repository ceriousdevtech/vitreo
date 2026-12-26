// SPDX-License-Identifier: LGPL-2.1-only
/// @file filter_graph_ext.cpp
/// @brief The Filter Graph Manager interfaces beyond the playback core:
/// IFilterGraph2 / IFilterGraph3, IBasicVideo2, IMediaFilter (IPersist),
/// IVideoFrameStep, IObjectWithSite, IAMGraphStreams, IAMOpenProgress,
/// IAMStats, IFilterChain, IGraphConfig, IGraphVersion, IPersistStream,
/// IQueueCommand, IRegisterServiceProvider, IServiceProvider,
/// IResourceManager, IMarshal (an aggregated free-threaded marshaler) and
/// IFilterMapper / IFilterMapper2 / IFilterMapper3 (an aggregated filter
/// mapper), plus COM aggregation of the graph itself.
///
/// The interface list and identities are measured
/// (tests/oracle_data/dshow_qi_census_probe{32,64}.expected), the behaviour
/// comes from Learn and tests/oracle_data/dshow_graph_ext_probe{32,64}.expected
/// (tools/oracle_probe/dshow_graph_ext_probe.cpp).

#include "filter_graph_internal.hpp"
#include "winapi/com/ole32/dshow_host.hpp"
#include "winapi/com/ole32/filter_mapper.hpp"
#include "winapi/core/guest_text.hpp"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

namespace vitreo::winapi::inline ole32 {

namespace {

using dshow::Iface;

// ---------------------------------------------------------------- constants
// SDK strmif.h / control.h / ocidl.h / servprov.h / objidl.h IIDs.
constexpr Guid IID_IFILTERGRAPH2{0x36b73882u, 0xc2c8u, 0x11cfu, {0x8b, 0x46, 0x00, 0x80, 0x5f, 0x6c, 0xef, 0x60}};
constexpr Guid IID_IFILTERGRAPH3{0xaaf38154u, 0xb80bu, 0x422fu, {0x91, 0xe6, 0xb6, 0x64, 0x67, 0x50, 0x9a, 0x07}};
constexpr Guid IID_IBASICVIDEO2{0x329bb360u, 0xf6eau, 0x11d1u, {0x90, 0x38, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x98}};
constexpr Guid IID_IMEDIAFILTER{0x56a86899u, 0x0ad4u, 0x11ceu, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
constexpr Guid IID_IPERSIST{0x0000010cu, 0x0000u, 0x0000u, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid IID_IVIDEOFRAMESTEP{0xe46a9787u, 0x2b71u, 0x444du, {0xa4, 0xb5, 0x1f, 0xab, 0x7b, 0x70, 0x8d, 0x6a}};
constexpr Guid IID_IOBJECTWITHSITE{0xfc4801a3u, 0x2ba9u, 0x11cfu, {0xa2, 0x29, 0x00, 0xaa, 0x00, 0x3d, 0x73, 0x52}};
constexpr Guid IID_IAMGRAPHSTREAMS{0x632105fau, 0x072eu, 0x11d3u, {0x8a, 0xf9, 0x00, 0xc0, 0x4f, 0xb6, 0xbd, 0x3d}};
constexpr Guid IID_IAMOPENPROGRESS{0x8e1c39a1u, 0xde53u, 0x11cfu, {0xaa, 0x63, 0x00, 0x80, 0xc7, 0x44, 0x52, 0x8d}};
constexpr Guid IID_IAMSTATS{0xbc9bcf80u, 0xdcd2u, 0x11d2u, {0xab, 0xf6, 0x00, 0xa0, 0xc9, 0x05, 0xf3, 0x75}};
constexpr Guid IID_IFILTERCHAIN{0xdcfbdcf6u, 0x0dc2u, 0x45f5u, {0x9a, 0xb2, 0x7c, 0x33, 0x0e, 0xa0, 0x9c, 0x29}};
constexpr Guid IID_IGRAPHCONFIG{0x03a1eb8eu, 0x32bfu, 0x4245u, {0x85, 0x02, 0x11, 0x4d, 0x08, 0xa9, 0xcb, 0x88}};
constexpr Guid IID_IGRAPHVERSION{0x56a868abu, 0x0ad4u, 0x11ceu, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
constexpr Guid IID_IPERSISTSTREAM{0x00000109u, 0x0000u, 0x0000u, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid IID_IQUEUECOMMAND{0x56a868b7u, 0x0ad4u, 0x11ceu, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
constexpr Guid IID_IREGISTERSERVICEPROVIDER{0x7b3a2f01u, 0x0751u, 0x48ddu, {0xb5, 0x56, 0x00, 0x47, 0x85, 0x17, 0x1c, 0x54}};
constexpr Guid IID_ISERVICEPROVIDER{0x6d5140c1u, 0x7436u, 0x11ceu, {0x80, 0x34, 0x00, 0xaa, 0x00, 0x60, 0x09, 0xfa}};
constexpr Guid IID_IRESOURCEMANAGER{0x56a868acu, 0x0ad4u, 0x11ceu, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
constexpr Guid IID_IMARSHAL_{0x00000003u, 0x0000u, 0x0000u, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid IID_IFILTERMAPPER{0x56a868a3u, 0x0ad4u, 0x11ceu, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
constexpr Guid IID_IFILTERMAPPER2{0xb79bb0b0u, 0x33c1u, 0x11d1u, {0xab, 0xe1, 0x00, 0xa0, 0xc9, 0x05, 0xf3, 0x75}};
constexpr Guid IID_IFILTERMAPPER3{0xb79bb0b1u, 0x33c1u, 0x11d1u, {0xab, 0xe1, 0x00, 0xa0, 0xc9, 0x05, 0xf3, 0x75}};
constexpr Guid IID_IBASEFILTER_{0x56a86895u, 0x0ad4u, 0x11ceu, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
constexpr Guid IID_IKSPROPERTYSET{0x31efac30u, 0x515cu, 0x11d0u, {0xa9, 0xaa, 0x00, 0xaa, 0x00, 0x61, 0xbe, 0x93}};
// uuids.h AM_KSPROPSETID_FrameStep; AM_PROPERTY_FRAMESTEP_STEP = 1,
// AM_PROPERTY_FRAMESTEP_CANSTEPMULTIPLE = 3.
constexpr Guid AM_KSPROPSETID_FRAMESTEP{0xc830acbdu, 0xab07u, 0x492fu, {0x88, 0x52, 0x45, 0xb6, 0x98, 0x7c, 0x29, 0x79}};

// winerror.h / vfwmsgs.h
constexpr u32 S_FALSE_ = 1u;
constexpr u32 E_INVALIDARG_ = 0x80070057u;
constexpr u32 E_UNEXPECTED_ = 0x8000FFFFu;
constexpr u32 HRESULT_ERROR_NOT_FOUND = 0x80070490u;
constexpr u32 VFW_E_NOT_IN_GRAPH_ = 0x8004025Fu;
constexpr u32 VFW_E_NOT_PAUSED_ = 0x80040225u;
constexpr u32 VFW_E_NOT_RUNNING_ = 0x80040226u;
constexpr u32 VFW_E_FRAME_STEP_UNSUPPORTED_ = 0x8004028Eu;
constexpr u32 VFW_E_NOT_STOPPED_ = 0x80040224u;
constexpr u32 AM_FILTER_FLAGS_REMOVABLE = 0x1u;
constexpr u32 AM_RENDEREX_RENDERTOEXISTINGRENDERERS = 0x1u;
constexpr u32 AM_INTF_SEARCH_INPUT_PIN = 0x1u;
constexpr u32 AM_INTF_SEARCH_OUTPUT_PIN = 0x2u;
constexpr u32 AM_INTF_SEARCH_FILTER = 0x4u;

/// The extension interfaces, in FilterGraphState::ext_ifaces order.
enum Ext : u32 {
    kMediaFilter,
    kFrameStep,
    kObjectWithSite,
    kGraphStreams,
    kOpenProgress,
    kStats,
    kFilterChain,
    kGraphConfig,
    kGraphVersion,
    kPersistStream,
    kQueueCommand,
    kRegisterService,
    kServiceProvider,
    kResourceManager,
    kExtCount,
    // Methods on objects outside ext_ifaces (the `this` is the graph's
    // IGraphBuilder / IBasicVideo / an enumerator).
    kGraph2 = 100,
    kBasicVideo2,
    kCacheEnum,
};

struct Method {
    const char* name;
    u16 stdcall_bytes;  ///< x86 bytes popped, `this` included
};

// Slots 3.. of each interface (SDK vtable order) with their x86 stdcall
// sizes. IAMStats' IDispatch slots reuse the graph's IDispatch thunks.
constexpr Method kMediaFilterMethods[] = {
    {"GetClassID", 8}, {"Stop", 4}, {"Pause", 4}, {"Run", 12},
    {"GetState", 12}, {"SetSyncSource", 8}, {"GetSyncSource", 8}};
constexpr Method kFrameStepMethods[] = {{"Step", 12}, {"CanStep", 12}, {"CancelStep", 4}};
constexpr Method kObjectWithSiteMethods[] = {{"SetSite", 8}, {"GetSite", 12}};
constexpr Method kGraphStreamsMethods[] = {
    {"FindUpstreamInterface", 20}, {"SyncUsingStreamOffset", 8}, {"SetMaxGraphLatency", 12}};
constexpr Method kOpenProgressMethods[] = {{"QueryProgress", 12}, {"AbortOperation", 4}};
constexpr Method kStatsMethods[] = {
    {"Reset", 4}, {"get_Count", 8}, {"GetValueByIndex", 36},
    {"GetValueByName", 36}, {"GetIndex", 16}, {"AddValue", 16}};
constexpr Method kFilterChainMethods[] = {
    {"StartChain", 12}, {"PauseChain", 12}, {"StopChain", 12}, {"RemoveChain", 12}};
constexpr Method kGraphConfigMethods[] = {
    {"Reconnect", 28}, {"Reconfigure", 20}, {"AddFilterToCache", 8},
    {"EnumCacheFilter", 8}, {"RemoveFilterFromCache", 8}, {"GetStartTime", 8},
    {"PushThroughData", 16}, {"SetFilterFlags", 12}, {"GetFilterFlags", 12},
    {"RemoveFilterEx", 12}};
constexpr Method kGraphVersionMethods[] = {{"QueryVersion", 8}};
constexpr Method kPersistStreamMethods[] = {
    {"GetClassID", 8}, {"IsDirty", 4}, {"Load", 8}, {"Save", 12}, {"GetSizeMax", 8}};
constexpr Method kQueueCommandMethods[] = {{"InvokeAtStreamTime", 44}, {"InvokeAtPresentationTime", 44}};
constexpr Method kRegisterServiceMethods[] = {{"RegisterService", 12}};
constexpr Method kServiceProviderMethods[] = {{"QueryService", 16}};
constexpr Method kResourceManagerMethods[] = {
    {"Register", 16}, {"RegisterGroup", 20}, {"RequestResource", 16},
    {"NotifyAcquire", 16}, {"NotifyRelease", 16}, {"CancelRequest", 12},
    {"SetFocus", 8}, {"ReleaseFocus", 8}};
// IFilterGraph2 (after IGraphBuilder) and IFilterGraph3.
constexpr Method kGraph2Methods[] = {
    {"AddSourceFilterForMoniker", 20}, {"ReconnectEx", 12}, {"RenderEx", 16},
    {"SetSyncSourceEx", 16}};
constexpr Method kBasicVideo2Methods[] = {{"GetPreferredAspectRatio", 12}};
// IEnumFilters over the IGraphConfig filter cache.
constexpr Method kCacheEnumMethods[] = {
    {"QueryInterface", 12}, {"AddRef", 4}, {"Release", 4},
    {"Next", 16}, {"Skip", 8}, {"Reset", 4}, {"Clone", 8}};

struct ExtTable {
    u32 id;
    const char* iface;
    const Method* methods;
    usize count;
    bool dispatch;  ///< IDispatch slots 3-6 precede the methods
};

constexpr ExtTable kTables[] = {
    {kMediaFilter, "MediaFilter", kMediaFilterMethods, std::size(kMediaFilterMethods), false},
    {kFrameStep, "VideoFrameStep", kFrameStepMethods, std::size(kFrameStepMethods), false},
    {kObjectWithSite, "ObjectWithSite", kObjectWithSiteMethods, std::size(kObjectWithSiteMethods), false},
    {kGraphStreams, "GraphStreams", kGraphStreamsMethods, std::size(kGraphStreamsMethods), false},
    {kOpenProgress, "OpenProgress", kOpenProgressMethods, std::size(kOpenProgressMethods), false},
    {kStats, "Stats", kStatsMethods, std::size(kStatsMethods), true},
    {kFilterChain, "FilterChain", kFilterChainMethods, std::size(kFilterChainMethods), false},
    {kGraphConfig, "GraphConfig", kGraphConfigMethods, std::size(kGraphConfigMethods), false},
    {kGraphVersion, "GraphVersion", kGraphVersionMethods, std::size(kGraphVersionMethods), false},
    {kPersistStream, "PersistStream", kPersistStreamMethods, std::size(kPersistStreamMethods), false},
    {kQueueCommand, "QueueCommand", kQueueCommandMethods, std::size(kQueueCommandMethods), false},
    {kRegisterService, "RegisterServiceProvider", kRegisterServiceMethods, std::size(kRegisterServiceMethods), false},
    {kServiceProvider, "ServiceProvider", kServiceProviderMethods, std::size(kServiceProviderMethods), false},
    {kResourceManager, "ResourceManager", kResourceManagerMethods, std::size(kResourceManagerMethods), false},
    {kGraph2, "Graph2", kGraph2Methods, std::size(kGraph2Methods), false},
    {kBasicVideo2, "BasicVideo2", kBasicVideo2Methods, std::size(kBasicVideo2Methods), false},
    {kCacheEnum, "CacheEnum", kCacheEnumMethods, std::size(kCacheEnumMethods), false},
};

std::string thunk_name(const ExtTable& t, const Method& method) {
    return std::string("Vitreo_FilterGraphExt_") + t.iface + "_" + method.name;
}

const ExtTable* table_for(u32 id) {
    for (const ExtTable& t : kTables) {
        if (t.id == id) return &t;
    }
    return nullptr;
}

constexpr guest_text::U16zLimits kText{0x8000, guest_text::OnFault::Truncate,
                                      guest_text::OnCap::Truncate};

// ------------------------------------------------------------ IAMStats
// Measured (dshow_graph_ext_probe stats_*): the statistics live in the
// process, not the graph -- a second graph sees the first one's entries.
struct StatEntry {
    std::u16string name;
    long count{0};
    double last{0}, sum{0}, sum_sq{0}, min{0}, max{0};
};
std::mutex g_stats_mutex;
std::vector<StatEntry> g_stats;

/// Index of @p name, or -1 (exact, case-sensitive match).
long stats_find(const std::u16string& name) {
    for (usize i = 0; i < g_stats.size(); ++i) {
        if (g_stats[i].name == name) return static_cast<long>(i);
    }
    return -1;
}

// ------------------------------------------------------------ cache enum
struct CacheEnumState {
    std::vector<GuestAddr> filters;  ///< AddRef'd snapshot
    usize position{0};
    u32 refs{1};
};
std::mutex g_cache_enum_mutex;
std::unordered_map<GuestAddr, CacheEnumState> g_cache_enums;

[[nodiscard]] i64 arg_i64(const Marshaler& m, usize index) {
    if (m.cpu_is_64bit()) return static_cast<i64>(m.arg(index));
    return static_cast<i64>(static_cast<u64>(m.arg32(index)) |
                            (static_cast<u64>(m.arg32(index + 1)) << 32));
}

void write_f64(Marshaler& m, GuestAddr at, double value) {
    if (at == 0) return;
    u64 bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    (void)m.write_u64(at, bits);
}

} // namespace

// ================================================================ thunks

void append_filter_graph_ext_thunks(DllExports& exports, ComCoreManager& mgr) {
    for (const ExtTable& t : kTables) {
        for (usize i = 0; i < t.count; ++i) {
            const u32 slot = t.id == kCacheEnum ? static_cast<u32>(i)
                                                : static_cast<u32>(i) + (t.dispatch ? 7u : 3u);
            const u32 id = t.id;
            exports.entries.push_back(ExportEntry{
                thunk_name(t, t.methods[i]), 0,
                [&mgr, id, slot](Marshaler& m) { m.set_return(mgr.filter_graph_ext_method(m, id, slot)); },
                t.methods[i].stdcall_bytes});
        }
    }
    static constexpr const char* kInner[] = {"QueryInterface", "AddRef", "Release"};
    static constexpr u16 kInnerBytes[] = {12, 4, 4};
    for (u32 slot = 0; slot < 3; ++slot) {
        exports.entries.push_back(ExportEntry{
            std::string("Vitreo_FilterGraph_Inner_") + kInner[slot], 0,
            [&mgr, slot](Marshaler& m) { m.set_return(mgr.filter_graph_inner_method(m, slot)); },
            kInnerBytes[slot]});
    }
}

// ============================================================== creation

bool ComCoreManager::create_filter_graph_ext(Marshaler& m, FilterGraphState& st, u32 sid) {
    const GuestAddr ps = guest_pointer_size(m);
    auto thunk = [&](const char* name) -> GuestAddr {
        auto r = get_filter_graph_thunk(m_thunks, name);
        return r.is_ok() ? r.value() : 0;
    };
    const GuestAddr qi = thunk("Vitreo_FilterGraph_QueryInterface");
    const GuestAddr addref = thunk("Vitreo_FilterGraph_AddRef");
    const GuestAddr release = thunk("Vitreo_FilterGraph_Release");
    const GuestAddr dispatch[4] = {
        thunk("Vitreo_FilterGraph_Dispatch_GetTypeInfoCount"),
        thunk("Vitreo_FilterGraph_Dispatch_GetTypeInfo"),
        thunk("Vitreo_FilterGraph_Dispatch_GetIDsOfNames"),
        thunk("Vitreo_FilterGraph_Dispatch_Invoke")};
    if (qi == 0 || addref == 0 || release == 0) return false;

    // Each object: {vtable*} immediately followed by its vtable.
    for (u32 id = 0; id < kExtCount; ++id) {
        const ExtTable* t = table_for(id);
        if (t == nullptr) return false;
        const usize slots = 3 + (t->dispatch ? 4 : 0) + t->count;
        const GuestAddr object = co_task_mem_alloc_guest((1 + slots) * ps);
        if (object == 0) return false;
        std::vector<GuestAddr> vtable;
        vtable.push_back(qi);
        vtable.push_back(addref);
        vtable.push_back(release);
        if (t->dispatch) vtable.insert(vtable.end(), std::begin(dispatch), std::end(dispatch));
        for (usize i = 0; i < t->count; ++i) {
            const GuestAddr fn = thunk(thunk_name(*t, t->methods[i]).c_str());
            if (fn == 0) return false;
            vtable.push_back(fn);
        }
        (void)m.write_ptr(object, object + ps);
        write_vtable(m, object + ps, vtable.data(), vtable.size());
        st.ext_ifaces[id] = object;
        std::lock_guard<std::mutex> lock(m_filter_graph_map_mutex);
        m_iface_to_filter_graph[object] = {sid, FilterGraphInterfaceKind::Extension};
    }

    if (st.outer != 0) {
        // The aggregated graph's own IUnknown (non-delegating).
        const GuestAddr inner = co_task_mem_alloc_guest(4 * ps);
        const GuestAddr inner_fns[3] = {thunk("Vitreo_FilterGraph_Inner_QueryInterface"),
                                        thunk("Vitreo_FilterGraph_Inner_AddRef"),
                                        thunk("Vitreo_FilterGraph_Inner_Release")};
        if (inner == 0 || inner_fns[0] == 0) return false;
        (void)m.write_ptr(inner, inner + ps);
        write_vtable(m, inner + ps, inner_fns, 3);
        st.inner_unknown = inner;
        std::lock_guard<std::mutex> lock(m_filter_graph_map_mutex);
        m_iface_to_filter_graph[inner] = {sid, FilterGraphInterfaceKind::InnerUnknown};
    }
    return true;
}

void ComCoreManager::destroy_filter_graph_ext(Marshaler& m, FilterGraphState& st) {
    for (auto& [guid, unk] : st.services) {
        (void)guid;
        if (unk != 0) guest_iunknown_release(m, unk);
    }
    st.services.clear();
    for (const GuestAddr f : st.filter_cache) (void)dshow_host().release(m, f);
    st.filter_cache.clear();
    if (st.mapper_inner != 0) {
        filter_mapper_release_inner(*this, m, st.mapper_inner);
        st.mapper_inner = 0;
    }
    if (st.ftm_inner != 0) {
        const u64 args[1] = {st.ftm_inner};
        (void)guest_vtable_call(m, st.ftm_inner, 2, args, 1);
        st.ftm_inner = 0;
    }
    std::lock_guard<std::mutex> lock(m_filter_graph_map_mutex);
    for (GuestAddr& object : st.ext_ifaces) {
        if (object == 0) continue;
        m_iface_to_filter_graph.erase(object);
        co_task_mem_free_guest(object);
        object = 0;
    }
    if (st.inner_unknown != 0) {
        m_iface_to_filter_graph.erase(st.inner_unknown);
        co_task_mem_free_guest(st.inner_unknown);
        st.inner_unknown = 0;
    }
}

// ============================================================ QueryInterface

GuestAddr ComCoreManager::resolve_filter_graph_ext(Marshaler& m, FilterGraphState& st,
                                                   const Guid& iid, bool& addref_graph) {
    addref_graph = true;
    struct Map { const Guid* iid; u32 ext; };
    static const Map kMap[] = {
        {&IID_IMEDIAFILTER, kMediaFilter}, {&IID_IPERSIST, kMediaFilter},
        {&IID_IVIDEOFRAMESTEP, kFrameStep}, {&IID_IOBJECTWITHSITE, kObjectWithSite},
        {&IID_IAMGRAPHSTREAMS, kGraphStreams}, {&IID_IAMOPENPROGRESS, kOpenProgress},
        {&IID_IAMSTATS, kStats}, {&IID_IFILTERCHAIN, kFilterChain},
        {&IID_IGRAPHCONFIG, kGraphConfig}, {&IID_IGRAPHVERSION, kGraphVersion},
        {&IID_IPERSISTSTREAM, kPersistStream}, {&IID_IQUEUECOMMAND, kQueueCommand},
        {&IID_IREGISTERSERVICEPROVIDER, kRegisterService},
        {&IID_ISERVICEPROVIDER, kServiceProvider}, {&IID_IRESOURCEMANAGER, kResourceManager},
    };
    for (const Map& e : kMap) {
        if (guid_equal(iid, *e.iid)) return st.ext_ifaces[e.ext];
    }
    if (guid_equal(iid, IID_IFILTERGRAPH2) || guid_equal(iid, IID_IFILTERGRAPH3)) {
        return st.graph_builder_iface;
    }
    if (guid_equal(iid, IID_IBASICVIDEO2)) return st.basic_video_iface;

    // Aggregated helpers: their QueryInterface AddRefs the controlling
    // unknown (this graph) itself.
    const bool marshal = guid_equal(iid, IID_IMARSHAL_);
    const bool mapper = guid_equal(iid, IID_IFILTERMAPPER) || guid_equal(iid, IID_IFILTERMAPPER2) ||
                        guid_equal(iid, IID_IFILTERMAPPER3);
    if (!marshal && !mapper) return 0;
    addref_graph = false;
    const GuestAddr controlling = filter_graph_controlling_unknown(st);
    GuestAddr inner = 0;
    if (marshal) {
        if (st.ftm_inner == 0) st.ftm_inner = ftm_create_inner(m, controlling);
        inner = st.ftm_inner;
    } else {
        if (st.mapper_inner == 0) {
            GuestAddr created = 0;
            if (filter_mapper_create_aggregated(*this, m, controlling, created) == com::S_OK) {
                st.mapper_inner = created;
            }
        }
        inner = st.mapper_inner;
    }
    if (inner == 0) return 0;
    dshow::DShowHost& host = dshow_host();
    const GuestAddr scratch = host.scratch(32);
    if (scratch == 0) return 0;
    (void)m.write_struct(scratch, iid);
    (void)m.write_ptr(scratch + 16, 0);
    const u32 hr = guest_query_interface(m, inner, scratch, scratch + 16);
    const GuestAddr out = static_cast<i32>(hr) >= 0
                              ? static_cast<GuestAddr>(m.read_ptr(scratch + 16).value_or(0))
                              : 0;
    host.free_scratch(scratch);
    return out;
}

u32 ComCoreManager::filter_graph_inner_method(Marshaler& m, u32 slot) {
    // The non-delegating IUnknown of an aggregated graph (measured,
    // dshow_graph_ext_probe aggregation): QI(IUnknown) returns it with its
    // own count; any other interface is AddRef'd through the controlling
    // unknown; the last Release destroys the graph.
    const GuestAddr self = m.arg_ptr(0);
    const auto binding = filter_graph_binding(self);
    auto* st = find_filter_graph_by_iface(self);
    if (!binding.has_value() || st == nullptr) return slot == 0 ? E_NOINTERFACE : 0;
    if (slot == 1) return ++st->ref_count;
    if (slot == 2) return release_filter_graph_ref(m, binding->filter_graph_id);
    const GuestAddr riid = m.arg_ptr(1);
    const GuestAddr ppv = m.arg_ptr(2);
    if (ppv == 0) return E_POINTER;
    (void)m.write_ptr(ppv, 0);
    auto iid = m.read_struct<Guid>(riid);
    if (riid == 0 || iid.is_err()) return E_INVALIDARG_;
    if (guid_equal(iid.value(), IID_IUNKNOWN)) {
        ++st->ref_count;
        (void)m.write_ptr(ppv, self);
        return com::S_OK;
    }
    GuestAddr out = resolve_filter_graph_iface(*st, iid.value());
    bool addref = true;
    if (out == 0) out = resolve_filter_graph_ext(m, *st, iid.value(), addref);
    if (out == 0) return E_NOINTERFACE;
    if (addref) guest_iunknown_add_ref(m, st->outer);
    (void)m.write_ptr(ppv, out);
    return com::S_OK;
}

// ================================================================ methods

u32 ComCoreManager::filter_graph_ext_method(Marshaler& m, u32 iface, u32 slot) {
    dshow::DShowHost& host = dshow_host();

    if (iface == kCacheEnum) {
        const GuestAddr self = m.arg_ptr(0);
        std::unique_lock<std::mutex> lock(g_cache_enum_mutex);
        auto it = g_cache_enums.find(self);
        if (it == g_cache_enums.end()) return E_INVALIDARG_;
        CacheEnumState& en = it->second;
        switch (slot) {
        case 0: {  // QueryInterface
            const GuestAddr ppv = m.arg_ptr(2);
            if (ppv == 0) return E_POINTER;
            (void)m.write_ptr(ppv, 0);
            auto iid = m.read_struct<Guid>(m.arg_ptr(1));
            if (iid.is_err()) return E_INVALIDARG_;
            if (!guid_equal(iid.value(), IID_IUNKNOWN) && !guid_equal(iid.value(), IID_IENUMFILTERS)) {
                return E_NOINTERFACE;
            }
            ++en.refs;
            (void)m.write_ptr(ppv, self);
            return com::S_OK;
        }
        case 1:
            return ++en.refs;
        case 2: {
            if (--en.refs > 0) return en.refs;
            std::vector<GuestAddr> filters = std::move(en.filters);
            g_cache_enums.erase(it);
            lock.unlock();
            for (const GuestAddr f : filters) (void)host.release(m, f);
            co_task_mem_free_guest(self);
            return 0;
        }
        case 3: {  // Next(ULONG, IBaseFilter**, ULONG*)
            const u32 want = m.arg32(1);
            const GuestAddr out = m.arg_ptr(2);
            const GuestAddr fetched = m.arg_ptr(3);
            if (out == 0) return E_POINTER;
            if (want != 1 && fetched == 0) return E_POINTER;
            const GuestAddr ps = guest_pointer_size(m);
            u32 n = 0;
            std::vector<GuestAddr> handed;
            while (n < want && en.position < en.filters.size()) {
                const GuestAddr f = en.filters[en.position++];
                (void)m.write_ptr(out + n * ps, f);
                handed.push_back(f);
                ++n;
            }
            lock.unlock();
            for (const GuestAddr f : handed) (void)host.add_ref(m, f);
            if (fetched != 0) (void)m.write_u32(fetched, n);
            return n == want ? com::S_OK : S_FALSE_;
        }
        case 4: {  // Skip(ULONG)
            const usize skip = m.arg32(1);
            const usize left = en.filters.size() - en.position;
            en.position += std::min(skip, left);
            return skip <= left ? com::S_OK : S_FALSE_;
        }
        case 5:  // Reset
            en.position = 0;
            return com::S_OK;
        case 6: {  // Clone(IEnumFilters**)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER;
            CacheEnumState copy{en.filters, en.position, 1};
            lock.unlock();
            const GuestAddr ps = guest_pointer_size(m);
            const GuestAddr object = co_task_mem_alloc_guest((1 + 7) * ps);
            if (object == 0) return E_OUTOFMEMORY;
            const ExtTable* t = table_for(kCacheEnum);
            std::vector<GuestAddr> vtable;
            for (usize i = 0; i < t->count; ++i) {
                auto r = get_filter_graph_thunk(m_thunks, thunk_name(*t, t->methods[i]));
                vtable.push_back(r.is_ok() ? r.value() : 0);
            }
            (void)m.write_ptr(object, object + ps);
            write_vtable(m, object + ps, vtable.data(), vtable.size());
            for (const GuestAddr f : copy.filters) (void)host.add_ref(m, f);
            {
                std::lock_guard<std::mutex> relock(g_cache_enum_mutex);
                g_cache_enums[object] = std::move(copy);
            }
            (void)m.write_ptr(out, object);
            return com::S_OK;
        }
        default:
            return E_NOTIMPL;
        }
    }

    auto* st = find_filter_graph_by_iface(m.arg_ptr(0));
    if (st == nullptr) return E_INVALIDARG_;
    const u32 sid = find_filter_graph_id_by_iface(m.arg_ptr(0));

    // Helpers on guest objects.
    const auto qi_object = [&](GuestAddr object, const Guid& iid) -> GuestAddr {
        return object == 0 ? 0 : host.query(m, object, iid);
    };
    const auto in_graph = [&](GuestAddr filter) {
        for (const auto& f : st->guest_filters) {
            if (f.filter == filter) return true;
        }
        return false;
    };
    const auto set_filter_clock = [&](GuestAddr filter, GuestAddr clock) {
        return host.call(m, filter, Iface::BaseFilter, 8, {clock});  // SetSyncSource
    };
    const auto replace_graph_clock = [&](GuestAddr clock) {
        if (clock != 0) (void)host.add_ref(m, clock);
        if (st->clock != 0) (void)host.release(m, st->clock);
        st->clock = clock;
        st->clock_none = clock == 0;
        for (const GuestAddr f : guest_filter_list(*st)) (void)set_filter_clock(f, clock);
    };
    // Pins of a filter, each AddRef'd.
    const auto pins_of = [&](GuestAddr filter) {
        std::vector<GuestAddr> pins;
        const GuestAddr scratch = host.scratch(32);
        if (scratch == 0) return pins;
        if (host.call(m, filter, Iface::BaseFilter, 10, {scratch}) == com::S_OK) {  // EnumPins
            const GuestAddr en = static_cast<GuestAddr>(m.read_ptr(scratch).value_or(0));
            for (u32 guard = 0; en != 0 && guard < 256; ++guard) {
                (void)m.write_ptr(scratch + 8, 0);
                if (host.call(m, en, Iface::EnumPins, 3, {1, scratch + 8, 0}) != com::S_OK) break;
                const GuestAddr p = static_cast<GuestAddr>(m.read_ptr(scratch + 8).value_or(0));
                if (p == 0) break;
                pins.push_back(p);
            }
            if (en != 0) (void)host.release(m, en);
        }
        host.free_scratch(scratch);
        return pins;
    };
    const auto pin_dir_output = [&](GuestAddr pin) {
        const GuestAddr scratch = host.scratch(8);
        (void)m.write_u32(scratch, 0);
        (void)host.call(m, pin, Iface::Pin, 9, {scratch});  // QueryDirection
        const bool out = m.memory().read_u32(scratch).value_or(0) == 1;
        host.free_scratch(scratch);
        return out;
    };
    const auto connected_to = [&](GuestAddr pin) -> GuestAddr {  // AddRef'd peer
        const GuestAddr scratch = host.scratch(8);
        (void)m.write_ptr(scratch, 0);
        const u32 hr = host.call(m, pin, Iface::Pin, 6, {scratch});
        const GuestAddr peer = hr == com::S_OK ? static_cast<GuestAddr>(m.read_ptr(scratch).value_or(0)) : 0;
        host.free_scratch(scratch);
        return peer;
    };
    const auto pin_owner = [&](GuestAddr pin) -> GuestAddr {  // not AddRef'd
        const GuestAddr info = host.scratch(288);
        GuestAddr filter = 0;
        if (host.call(m, pin, Iface::Pin, 8, {info}) == com::S_OK) {  // QueryPinInfo
            filter = static_cast<GuestAddr>(m.read_ptr(info).value_or(0));
            if (filter != 0) (void)host.release(m, filter);
        }
        host.free_scratch(info);
        return filter;
    };
    const auto release_pins = [&](const std::vector<GuestAddr>& pins) {
        for (const GuestAddr p : pins) (void)host.release(m, p);
    };

    switch (iface) {
    // ------------------------------------------------ IFilterGraph2 / 3
    case kGraph2:
        switch (slot) {
        case 3: {  // AddSourceFilterForMoniker(IMoniker*, IBindCtx*, LPCWSTR, IBaseFilter**)
            const GuestAddr moniker = m.arg_ptr(1);
            const GuestAddr ctx = m.arg_ptr(2);
            const GuestAddr name = m.arg_ptr(3);
            const GuestAddr out = m.arg_ptr(4);
            // Windows faults on a NULL moniker or out pointer (on the graph's
            // own thread; dshow_graph_ext_probe); Vitreo answers E_POINTER.
            if (moniker == 0 || out == 0) return E_POINTER;
            const GuestAddr scratch = host.scratch(32);
            (void)m.write_struct(scratch, IID_IBASEFILTER_);
            (void)m.write_ptr(scratch + 16, 0);
            // IMoniker::BindToObject(pbc, pmkToLeft, riidResult, ppvResult) (slot 8).
            const u64 args[5] = {moniker, ctx, 0, scratch, scratch + 16};
            const u32 hr = guest_vtable_call(m, moniker, 8, args, 5);
            const GuestAddr filter = static_cast<i32>(hr) >= 0
                                         ? static_cast<GuestAddr>(m.read_ptr(scratch + 16).value_or(0))
                                         : 0;
            host.free_scratch(scratch);
            if (static_cast<i32>(hr) < 0 || filter == 0) return static_cast<i32>(hr) < 0 ? hr : E_FAIL;
            std::u16string requested;
            if (name != 0) requested = guest_text::read_u16z(m.memory(), name, kText).value_or(u"");
            const u32 add = add_filter_internal(m, *st, filter, name != 0 ? &requested : nullptr);
            if (static_cast<i32>(add) < 0) {
                (void)host.release(m, filter);
                return add;
            }
            st->dirty = true;
            (void)m.write_ptr(out, filter);  // the BindToObject reference
            return add;
        }
        case 4: {  // ReconnectEx(IPin*, const AM_MEDIA_TYPE*)
            const GuestAddr pin = m.arg_ptr(1);
            const GuestAddr pmt = m.arg_ptr(2);
            if (pin == 0) return E_POINTER;  // measured
            if (st->filter_state != 0) return VFW_E_NOT_STOPPED_;
            const GuestAddr peer = connected_to(pin);
            if (peer == 0) return VFW_E_NOT_CONNECTED;
            const bool out = pin_dir_output(pin);
            const GuestAddr out_pin = out ? pin : peer;
            const GuestAddr in_pin = out ? peer : pin;
            (void)host.call(m, out_pin, Iface::Pin, 5, {});  // Disconnect
            (void)host.call(m, in_pin, Iface::Pin, 5, {});
            const u32 hr = host.call(m, out_pin, Iface::Pin, 3, {in_pin, pmt});  // Connect
            (void)host.release(m, peer);
            return hr;
        }
        case 5: {  // RenderEx(IPin*, DWORD, DWORD*)
            const GuestAddr pin = m.arg_ptr(1);
            const u32 flags = m.arg32(2);
            const GuestAddr reserved = m.arg_ptr(3);
            // Measured order: flags, then pvContext, then the pin.
            if ((flags & ~AM_RENDEREX_RENDERTOEXISTINGRENDERERS) != 0) return E_INVALIDARG_;
            if (reserved != 0) return E_INVALIDARG_;
            if (pin == 0) return E_POINTER;
            if (flags != 0) {
                VITREO_QUARTZ_UNIMPLEMENTED_ONCE(
                    "IFilterGraph2::RenderEx: AM_RENDEREX_RENDERTOEXISTINGRENDERERS");
                return E_NOTIMPL;
            }
            return filter_graph_render(m);  // Render(pin): same `this` and pin
        }
        case 6: {  // SetSyncSourceEx(IReferenceClock*, IReferenceClock*, IBaseFilter*)
            const GuestAddr most = m.arg_ptr(1);
            const GuestAddr for_filter = m.arg_ptr(2);
            const GuestAddr filter = m.arg_ptr(3);
            // Measured (fg3_setsyncex_*): (NULL,NULL,NULL) S_OK;
            // (clock,NULL,any) E_POINTER; (NULL,NULL,filter) E_INVALIDARG;
            // (clock,clock,filter) S_OK even for a filter not in the graph,
            // which then reports that clock while the graph keeps the first.
            if (most != 0 && for_filter == 0) return E_POINTER;
            if (most == 0 && for_filter == 0) {
                if (filter != 0) return E_INVALIDARG_;
                replace_graph_clock(0);
                return com::S_OK;
            }
            replace_graph_clock(most);
            if (filter != 0) (void)set_filter_clock(filter, for_filter);
            return com::S_OK;
        }
        default:
            return E_NOTIMPL;
        }

    case kBasicVideo2:
        return filter_graph_basic_video(m, 32);  // GetPreferredAspectRatio

    // ------------------------------------------------ IMediaFilter
    case kMediaFilter:
        switch (slot) {
        case 3: {  // GetClassID: CLSID_FilterGraph for both classes (measured)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER;
            (void)m.write_struct(out, CLSID_FILTERGRAPH);
            return com::S_OK;
        }
        case 4:
            return filter_graph_media_control_stop(m);
        case 5:
            return filter_graph_media_control_pause(m);
        case 6: {  // Run(REFERENCE_TIME tStart)
            const i64 start = arg_i64(m, 1);
            if (start != 0) st->run_start_override = start;
            const u32 hr = filter_graph_media_control_run(m);
            st->run_start_override.reset();
            return hr;
        }
        case 7:  // GetState(DWORD, FILTER_STATE*): IMediaControl::GetState's rules
            return filter_graph_media_control_get_state(m);
        case 8: {  // SetSyncSource(IReferenceClock*)
            replace_graph_clock(m.arg_ptr(1));
            return com::S_OK;
        }
        case 9: {  // GetSyncSource(IReferenceClock**)
            const GuestAddr out = m.arg_ptr(1);
            // Windows faults on NULL (dshow_graph_ext_probe).
            if (out == 0) return E_POINTER;
            (void)m.write_ptr(out, st->clock);
            if (st->clock != 0) (void)host.add_ref(m, st->clock);
            // Measured: S_OK before any clock is chosen, S_FALSE after an
            // explicit SetSyncSource(NULL).
            return st->clock == 0 && st->clock_none ? S_FALSE_ : com::S_OK;
        }
        default:
            return E_NOTIMPL;
        }

    // ------------------------------------------------ IVideoFrameStep
    case kFrameStep: {
        if (slot == 5) return com::S_OK;  // CancelStep: no step in progress
        const u32 count_or_multiple = m.arg32(1);
        const GuestAddr object = m.arg_ptr(2);
        std::vector<GuestAddr> candidates;
        if (object != 0) candidates.push_back(object);
        else candidates = guest_filter_list(*st);
        // Learn "Frame Stepping": a renderer supports it through
        // IKsPropertySet AM_KSPROPSETID_FrameStep.
        const u32 property = slot == 4 && count_or_multiple != 0 ? 3u : 1u;
        bool supported = false;
        for (const GuestAddr c : candidates) {
            const GuestAddr ks = qi_object(c, IID_IKSPROPERTYSET);
            if (ks == 0) continue;
            const GuestAddr scratch = host.scratch(32);
            (void)m.write_struct(scratch, AM_KSPROPSETID_FRAMESTEP);
            (void)m.write_u32(scratch + 16, 0);
            // IKsPropertySet::QuerySupported(guidPropSet, dwPropID, pTypeSupport) (slot 5).
            const u64 args[4] = {ks, scratch, property, scratch + 16};
            const u32 hr = guest_vtable_call(m, ks, 5, args, 4);
            supported = hr == com::S_OK && (m.memory().read_u32(scratch + 16).value_or(0) & 2u) != 0;
            host.free_scratch(scratch);
            (void)host.release(m, ks);
            if (supported) break;
        }
        if (slot == 4) return supported ? com::S_OK : S_FALSE_;  // CanStep (measured S_FALSE)
        // Step(DWORD, IUnknown*)
        if (!supported) return VFW_E_FRAME_STEP_UNSUPPORTED_;  // measured
        VITREO_QUARTZ_UNIMPLEMENTED_ONCE("IVideoFrameStep::Step: stepping a renderer");
        return E_NOTIMPL;
    }

    // ------------------------------------------------ IObjectWithSite
    case kObjectWithSite:
        if (slot == 3) {  // SetSite: the site is held without a reference (measured)
            st->site = m.arg_ptr(1);
            return com::S_OK;
        }
        {   // GetSite(REFIID, void**)
            const GuestAddr riid = m.arg_ptr(1);
            const GuestAddr ppv = m.arg_ptr(2);
            if (ppv == 0) return E_POINTER;
            // Measured: no site is E_NOINTERFACE with *ppv untouched.
            if (st->site == 0) return E_NOINTERFACE;
            return guest_query_interface(m, st->site, riid, ppv);
        }

    // ------------------------------------------------ IAMGraphStreams
    case kGraphStreams:
        switch (slot) {
        case 3: {  // FindUpstreamInterface(IPin*, REFIID, void**, DWORD)
            const GuestAddr pin = m.arg_ptr(1);
            const GuestAddr riid = m.arg_ptr(2);
            const GuestAddr ppv = m.arg_ptr(3);
            const u32 flags = m.arg32(4);
            // Windows faults on a NULL pin; Vitreo answers E_POINTER.
            if (pin == 0 || ppv == 0 || riid == 0) return E_POINTER;
            (void)m.write_ptr(ppv, 0);
            auto iid = m.read_struct<Guid>(riid);
            if (iid.is_err()) return E_INVALIDARG_;
            // Upstream walk: an input pin, then the output pin it is
            // connected to, that pin's filter, and that filter's inputs.
            std::vector<GuestAddr> work{pin};
            (void)host.add_ref(m, pin);
            std::vector<GuestAddr> visited;
            GuestAddr found = 0;
            while (!work.empty() && found == 0 && visited.size() < 1024) {
                const GuestAddr p = work.back();
                work.pop_back();
                if (std::find(visited.begin(), visited.end(), p) != visited.end()) {
                    (void)host.release(m, p);
                    continue;
                }
                visited.push_back(p);
                const bool output = pin_dir_output(p);
                if (!output) {
                    if ((flags & AM_INTF_SEARCH_INPUT_PIN) != 0) found = qi_object(p, iid.value());
                    if (found == 0) {
                        const GuestAddr peer = connected_to(p);
                        if (peer != 0) work.push_back(peer);
                    }
                } else {
                    if ((flags & AM_INTF_SEARCH_OUTPUT_PIN) != 0) found = qi_object(p, iid.value());
                    const GuestAddr owner = pin_owner(p);
                    if (found == 0 && owner != 0 && (flags & AM_INTF_SEARCH_FILTER) != 0) {
                        found = qi_object(owner, iid.value());
                    }
                    if (found == 0 && owner != 0) {
                        for (const GuestAddr q : pins_of(owner)) {
                            if (!pin_dir_output(q)) work.push_back(q);
                            else (void)host.release(m, q);
                        }
                    }
                }
                (void)host.release(m, p);
            }
            release_pins(work);
            if (found == 0) return E_NOINTERFACE;
            (void)m.write_ptr(ppv, found);
            return com::S_OK;
        }
        case 4:  // SyncUsingStreamOffset(BOOL)
            st->sync_using_stream_offset = m.arg32(1) != 0;
            if (st->sync_using_stream_offset) {
                VITREO_QUARTZ_UNIMPLEMENTED_ONCE(
                    "IAMGraphStreams::SyncUsingStreamOffset: push-source stream offsets are not applied");
            }
            return com::S_OK;
        case 5:  // SetMaxGraphLatency(REFERENCE_TIME)
            // Measured: E_FAIL while stream offsets are off.
            if (!st->sync_using_stream_offset) return E_FAIL;
            st->max_graph_latency = arg_i64(m, 1);
            return com::S_OK;
        default:
            return E_NOTIMPL;
        }

    // ------------------------------------------------ IAMOpenProgress
    case kOpenProgress: {
        // Delegated to the first filter that exposes it (the source);
        // measured with none: E_NOINTERFACE, and QueryProgress zeroes both.
        GuestAddr progress = 0;
        for (const GuestAddr f : guest_filter_list(*st)) {
            progress = qi_object(f, IID_IAMOPENPROGRESS);
            if (progress != 0) break;
        }
        if (slot == 3) {
            const GuestAddr total = m.arg_ptr(1);
            const GuestAddr current = m.arg_ptr(2);
            if (progress == 0) {
                if (total != 0) (void)m.write_u64(total, 0);
                if (current != 0) (void)m.write_u64(current, 0);
                return E_NOINTERFACE;
            }
            const u64 args[3] = {progress, total, current};
            const u32 hr = guest_vtable_call(m, progress, 3, args, 3);
            (void)host.release(m, progress);
            return hr;
        }
        if (progress == 0) return E_NOINTERFACE;
        const u64 args[1] = {progress};
        const u32 hr = guest_vtable_call(m, progress, 4, args, 1);
        (void)host.release(m, progress);
        return hr;
    }

    // ------------------------------------------------ IAMStats
    case kStats: {
        std::lock_guard<std::mutex> lock(g_stats_mutex);
        const auto write_values = [&](const StatEntry& e, GuestAddr count, GuestAddr last,
                                      GuestAddr average, GuestAddr stddev, GuestAddr min,
                                      GuestAddr max) {
            if (count != 0) (void)m.write_u32(count, static_cast<u32>(e.count));
            const double avg = e.count > 0 ? e.sum / e.count : 0.0;
            double sd = 0.0;
            if (e.count > 1) {
                const double var = (e.sum_sq - e.sum * e.sum / e.count) / (e.count - 1);
                sd = var > 0 ? std::sqrt(var) : 0.0;
            }
            write_f64(m, last, e.last);
            write_f64(m, average, avg);
            write_f64(m, stddev, sd);
            write_f64(m, min, e.min);
            write_f64(m, max, e.max);
        };
        switch (slot) {
        case 7:  // Reset: entries stay, their values return to zero (measured)
            for (StatEntry& e : g_stats) e = StatEntry{e.name};
            return com::S_OK;
        case 8: {  // get_Count(LONG*)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER;
            (void)m.write_u32(out, static_cast<u32>(g_stats.size()));
            return com::S_OK;
        }
        case 9: {  // GetValueByIndex(long, BSTR*, long*, double* x5)
            const long index = static_cast<i32>(m.arg32(1));
            if (index < 0 || static_cast<usize>(index) >= g_stats.size()) return E_INVALIDARG_;
            const StatEntry& e = g_stats[static_cast<usize>(index)];
            const GuestAddr name_out = m.arg_ptr(2);
            if (name_out != 0) {
                const GuestAddr bstr = allocate_bstr(m, e.name);
                if (bstr == 0) return E_OUTOFMEMORY;
                (void)m.write_ptr(name_out, bstr);
            }
            write_values(e, m.arg_ptr(3), m.arg_ptr(4), m.arg_ptr(5), m.arg_ptr(6), m.arg_ptr(7),
                         m.arg_ptr(8));
            return com::S_OK;
        }
        case 10: {  // GetValueByName(BSTR, long*, long*, double* x5)
            const GuestAddr name = m.arg_ptr(1);
            if (name == 0) return E_POINTER;
            const std::u16string key = guest_text::read_u16z(m.memory(), name, kText).value_or(u"");
            // Measured (stats_byname_missing): an unknown name succeeds; the
            // entry is created as GetIndex(name, TRUE) would.
            long index = stats_find(key);
            if (index < 0) {
                g_stats.push_back(StatEntry{key});
                index = static_cast<long>(g_stats.size() - 1);
            }
            if (m.arg_ptr(2) != 0) (void)m.write_u32(m.arg_ptr(2), static_cast<u32>(index));
            write_values(g_stats[static_cast<usize>(index)], m.arg_ptr(3), m.arg_ptr(4),
                         m.arg_ptr(5), m.arg_ptr(6), m.arg_ptr(7), m.arg_ptr(8));
            return com::S_OK;
        }
        case 11: {  // GetIndex(BSTR, long bCreate, long*)
            const GuestAddr name = m.arg_ptr(1);
            const bool create = m.arg32(2) != 0;
            const GuestAddr out = m.arg_ptr(3);
            if (name == 0 || out == 0) return E_POINTER;
            const std::u16string key = guest_text::read_u16z(m.memory(), name, kText).value_or(u"");
            long index = stats_find(key);
            if (index < 0) {
                // Measured: HRESULT_FROM_WIN32(ERROR_NOT_FOUND), *plIndex untouched.
                if (!create) return HRESULT_ERROR_NOT_FOUND;
                g_stats.push_back(StatEntry{key});
                index = static_cast<long>(g_stats.size() - 1);
            }
            (void)m.write_u32(out, static_cast<u32>(index));
            return com::S_OK;
        }
        case 12: {  // AddValue(long, double)
            const long index = static_cast<i32>(m.arg32(1));
            if (index < 0 || static_cast<usize>(index) >= g_stats.size()) return E_INVALIDARG_;
            const double v = m.arg_f64(2);
            StatEntry& e = g_stats[static_cast<usize>(index)];
            e.min = e.count == 0 ? v : std::min(e.min, v);
            e.max = e.count == 0 ? v : std::max(e.max, v);
            ++e.count;
            e.last = v;
            e.sum += v;
            e.sum_sq += v * v;
            return com::S_OK;
        }
        default:
            return E_NOTIMPL;
        }
    }

    // ------------------------------------------------ IFilterChain
    case kFilterChain: {
        const GuestAddr start = m.arg_ptr(1);
        const GuestAddr end = m.arg_ptr(2);
        // Measured state rules come first: StartChain needs Running
        // (VFW_E_NOT_RUNNING), PauseChain Paused (VFW_E_NOT_PAUSED);
        // StopChain(NULL, NULL) is S_OK; RemoveChain(NULL) E_POINTER.
        if (slot == 3 && st->filter_state != 2) return VFW_E_NOT_RUNNING_;
        if (slot == 4 && st->filter_state != 1) return VFW_E_NOT_PAUSED_;
        if (start == 0) return slot == 5 ? com::S_OK : E_POINTER;
        if (!in_graph(start)) return VFW_E_NOT_IN_GRAPH_;
        // The chain: from the start filter downstream while each filter has
        // one connected output whose peer filter has one connected input,
        // ending at `end` (included) when given.
        std::vector<GuestAddr> chain{start};
        GuestAddr cur = start;
        for (u32 guard = 0; guard < 256 && cur != end; ++guard) {
            std::vector<GuestAddr> pins = pins_of(cur);
            GuestAddr next = 0;
            u32 connected_outputs = 0;
            for (const GuestAddr p : pins) {
                if (!pin_dir_output(p)) continue;
                const GuestAddr peer = connected_to(p);
                if (peer == 0) continue;
                ++connected_outputs;
                next = pin_owner(peer);
                (void)host.release(m, peer);
            }
            release_pins(pins);
            if (connected_outputs != 1 || next == 0) break;
            u32 connected_inputs = 0;
            std::vector<GuestAddr> next_pins = pins_of(next);
            for (const GuestAddr p : next_pins) {
                if (pin_dir_output(p)) continue;
                const GuestAddr peer = connected_to(p);
                if (peer != 0) {
                    ++connected_inputs;
                    (void)host.release(m, peer);
                }
            }
            release_pins(next_pins);
            if (connected_inputs != 1) break;
            chain.push_back(next);
            cur = next;
        }
        if (end != 0 && chain.back() != end) return E_INVALIDARG_;
        u32 result = com::S_OK;
        // Downstream filters change state first, as the graph does.
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            u32 hr = com::S_OK;
            if (slot == 3) hr = host.call(m, *it, Iface::BaseFilter, 6, {static_cast<u64>(st->seek_run_start)});
            else if (slot == 4) hr = host.call(m, *it, Iface::BaseFilter, 5, {});
            else hr = host.call(m, *it, Iface::BaseFilter, 4, {});  // Stop (StopChain, RemoveChain)
            if (static_cast<i32>(hr) < 0 && result == com::S_OK) result = hr;
        }
        if (slot == 6) {
            for (const GuestAddr f : chain) {
                // RemoveFilter(f) with `this` = the graph.
                const u64 args[2] = {st->graph_builder_iface, f};
                (void)guest_vtable_call(m, st->graph_builder_iface, 4, args, 2);
            }
            st->dirty = true;
        }
        return result;
    }

    // ------------------------------------------------ IGraphConfig
    case kGraphConfig:
        switch (slot) {
        case 3: {  // Reconnect(IPin*, IPin*, const AM_MEDIA_TYPE*, IBaseFilter*, HANDLE, DWORD)
            if (m.arg_ptr(1) == 0 && m.arg_ptr(2) == 0) return E_INVALIDARG_;  // measured
            VITREO_QUARTZ_UNIMPLEMENTED_ONCE("IGraphConfig::Reconnect: dynamic reconnection");
            return E_NOTIMPL;
        }
        case 4: {  // Reconfigure(IGraphConfigCallback*, PVOID, DWORD, HANDLE)
            const GuestAddr callback = m.arg_ptr(1);
            // Windows faults on NULL; Vitreo answers E_POINTER.
            if (callback == 0) return E_POINTER;
            // IGraphConfigCallback::Reconfigure(PVOID pvContext, DWORD dwFlags) (slot 3).
            const u64 args[3] = {callback, m.arg_ptr(2), m.arg32(3)};
            return guest_vtable_call(m, callback, 3, args, 3);
        }
        case 5: {  // AddFilterToCache(IBaseFilter*)
            const GuestAddr filter = m.arg_ptr(1);
            if (filter == 0) return E_POINTER;
            // Measured: already cached is S_FALSE; a filter in the graph
            // leaves the graph and enters the cache (S_OK); one outside
            // the graph is cached with S_FALSE.
            if (std::find(st->filter_cache.begin(), st->filter_cache.end(), filter) !=
                st->filter_cache.end()) {
                return S_FALSE_;
            }
            (void)host.add_ref(m, filter);
            st->filter_cache.push_back(filter);
            if (!in_graph(filter)) return S_FALSE_;
            const u64 args[2] = {st->graph_builder_iface, filter};
            (void)guest_vtable_call(m, st->graph_builder_iface, 4, args, 2);  // RemoveFilter
            st->dirty = true;
            return com::S_OK;
        }
        case 6: {  // EnumCacheFilter(IEnumFilters**)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER;
            const GuestAddr ps = guest_pointer_size(m);
            const GuestAddr object = co_task_mem_alloc_guest((1 + 7) * ps);
            if (object == 0) return E_OUTOFMEMORY;
            const ExtTable* t = table_for(kCacheEnum);
            std::vector<GuestAddr> vtable;
            for (usize i = 0; i < t->count; ++i) {
                auto r = get_filter_graph_thunk(m_thunks, thunk_name(*t, t->methods[i]));
                vtable.push_back(r.is_ok() ? r.value() : 0);
            }
            (void)m.write_ptr(object, object + ps);
            write_vtable(m, object + ps, vtable.data(), vtable.size());
            for (const GuestAddr f : st->filter_cache) (void)host.add_ref(m, f);
            {
                std::lock_guard<std::mutex> lock(g_cache_enum_mutex);
                g_cache_enums[object] = CacheEnumState{st->filter_cache, 0, 1};
            }
            (void)m.write_ptr(out, object);
            return com::S_OK;
        }
        case 7: {  // RemoveFilterFromCache(IBaseFilter*)
            const GuestAddr filter = m.arg_ptr(1);
            if (filter == 0) return E_POINTER;
            auto it = std::find(st->filter_cache.begin(), st->filter_cache.end(), filter);
            if (it == st->filter_cache.end()) return S_FALSE_;  // measured
            st->filter_cache.erase(it);
            (void)host.release(m, filter);
            return com::S_OK;
        }
        case 8: {  // GetStartTime(REFERENCE_TIME*)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER;
            // Measured (stopped): VFW_E_WRONG_STATE with *prtStart zeroed.
            if (st->filter_state != 2) {
                (void)m.write_u64(out, 0);
                return VFW_E_WRONG_STATE;
            }
            (void)m.write_u64(out, static_cast<u64>(st->seek_run_start));
            return com::S_OK;
        }
        case 9: {  // PushThroughData(IPin*, IPinConnection*, HANDLE)
            if (m.arg_ptr(1) == 0) return E_POINTER;  // Windows faults
            VITREO_QUARTZ_UNIMPLEMENTED_ONCE("IGraphConfig::PushThroughData");
            return E_NOTIMPL;
        }
        case 10:    // SetFilterFlags(IBaseFilter*, DWORD)
        case 11: {  // GetFilterFlags(IBaseFilter*, DWORD*)
            const GuestAddr filter = m.arg_ptr(1);
            if (slot == 10 && (m.arg32(2) & ~AM_FILTER_FLAGS_REMOVABLE) != 0) return E_INVALIDARG_;
            if (filter == 0) return E_POINTER;
            if (slot == 11 && m.arg_ptr(2) == 0) return E_POINTER;
            if (!in_graph(filter)) return VFW_E_NOT_IN_GRAPH_;
            auto it = std::find_if(st->filter_flags.begin(), st->filter_flags.end(),
                                   [&](const auto& e) { return e.first == filter; });
            if (slot == 10) {
                if (it == st->filter_flags.end()) st->filter_flags.emplace_back(filter, m.arg32(2));
                else it->second = m.arg32(2);
                return com::S_OK;
            }
            (void)m.write_u32(m.arg_ptr(2), it == st->filter_flags.end() ? 0u : it->second);
            return com::S_OK;
        }
        case 12: {  // RemoveFilterEx(IBaseFilter*, DWORD)
            const GuestAddr filter = m.arg_ptr(1);
            if (filter == 0) return E_POINTER;
            const u32 flags = m.arg32(2);
            if ((flags & ~1u) != 0) return E_INVALIDARG_;
            if ((flags & 1u) != 0) {  // REMFILTERF_LEAVECONNECTED
                VITREO_QUARTZ_UNIMPLEMENTED_ONCE("IGraphConfig::RemoveFilterEx: REMFILTERF_LEAVECONNECTED");
                return E_NOTIMPL;
            }
            st->dirty = true;
            return filter_graph_remove_filter(m);  // same `this` and filter
        }
        default:
            return E_NOTIMPL;
        }

    // ------------------------------------------------ IGraphVersion
    case kGraphVersion: {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) return E_POINTER;
        // Measured: 0 for a new graph, +1 for each AddFilter / RemoveFilter.
        (void)m.write_u32(out, st->filter_list_version);
        return com::S_OK;
    }

    // ------------------------------------------------ IPersistStream
    case kPersistStream:
        switch (slot) {
        case 3: {
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER;
            (void)m.write_struct(out, CLSID_FILTERGRAPH);
            return com::S_OK;
        }
        case 4:  // IsDirty: a new graph is dirty (measured)
            return st->dirty ? com::S_OK : S_FALSE_;
        default:
            VITREO_QUARTZ_UNIMPLEMENTED_ONCE(
                "IPersistStream on the filter graph: Load / Save / GetSizeMax (the .grf stream format)");
            return E_NOTIMPL;
        }

    // ------------------------------------------------ IQueueCommand
    case kQueueCommand:
        if (m.arg_ptr(1) != 0) (void)m.write_ptr(m.arg_ptr(1), 0);
        VITREO_QUARTZ_UNIMPLEMENTED_ONCE("IQueueCommand: deferred commands");
        return E_NOTIMPL;

    // ------------------------------------------------ services
    case kRegisterService: {  // RegisterService(REFGUID, IUnknown*)
        const GuestAddr guid_ptr = m.arg_ptr(1);
        const GuestAddr unk = m.arg_ptr(2);
        auto guid = m.read_struct<Guid>(guid_ptr);
        if (guid_ptr == 0 || guid.is_err()) return E_POINTER;
        auto it = std::find_if(st->services.begin(), st->services.end(),
                               [&](const auto& e) { return guid_equal(e.first, guid.value()); });
        // Measured: registering over a live entry is E_FAIL; NULL removes
        // (S_OK even when nothing is registered).
        if (unk == 0) {
            if (it != st->services.end()) {
                const GuestAddr old = it->second;
                st->services.erase(it);
                guest_iunknown_release(m, old);
            }
            return com::S_OK;
        }
        if (it != st->services.end()) return E_FAIL;
        guest_iunknown_add_ref(m, unk);
        st->services.emplace_back(guid.value(), unk);
        return com::S_OK;
    }
    case kServiceProvider: {  // QueryService(REFGUID, REFIID, void**)
        const GuestAddr guid_ptr = m.arg_ptr(1);
        const GuestAddr riid = m.arg_ptr(2);
        const GuestAddr ppv = m.arg_ptr(3);
        if (ppv == 0) return E_POINTER;
        (void)m.write_ptr(ppv, 0);
        auto guid = m.read_struct<Guid>(guid_ptr);
        if (guid_ptr == 0 || guid.is_err()) return E_POINTER;
        for (const auto& [g, unk] : st->services) {
            if (guid_equal(g, guid.value())) return guest_query_interface(m, unk, riid, ppv);
        }
        return E_NOINTERFACE;  // measured
    }

    // ------------------------------------------------ IResourceManager
    case kResourceManager:
        // Measured: Register / RegisterGroup are E_NOTIMPL on Windows, so no
        // token can exist and every token-taking method fails as measured
        // for an unknown token; the focus methods succeed.
        switch (slot) {
        case 3:
        case 4:
            return E_NOTIMPL;
        case 5:  // RequestResource
        case 7:  // NotifyRelease
        case 8:  // CancelRequest
            return E_INVALIDARG_;
        case 6:  // NotifyAcquire
            return E_UNEXPECTED_;
        default:  // SetFocus / ReleaseFocus
            return com::S_OK;
        }

    default:
        (void)sid;
        return E_NOTIMPL;
    }
}

} // namespace vitreo::winapi::ole32
