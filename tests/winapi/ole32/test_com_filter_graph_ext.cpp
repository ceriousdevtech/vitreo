// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_com_filter_graph_ext.cpp
/// @brief The Filter Graph Manager's remaining interfaces and aggregation
/// (filter_graph_ext.cpp). Expected values come from
/// tests/oracle_data/dshow_qi_census_probe{32,64}.expected and
/// tests/oracle_data/dshow_graph_ext_probe{32,64}.expected (Windows 11),
/// read from the files; x86 and x64 are identical there.

#include "com_test_common.hpp"
#include "com_test_filter_graph_fixture.hpp"

#include <fstream>
#include <map>
#include <sstream>

namespace {

struct NamedIid {
    const char* name;
    Guid iid;
};

// SDK headers (strmif.h, control.h, ocidl.h, objidl.h, servprov.h): every
// interface the census found on CLSID_FilterGraph.
const NamedIid kCensus[] = {
    {"IAMGraphStreams", {0x632105FAU, 0x072EU, 0x11d3U, {0x8A, 0xF9, 0x00, 0xC0, 0x4F, 0xB6, 0xBD, 0x3D}}},
    {"IAMOpenProgress", {0x8E1C39A1U, 0xDE53U, 0x11cfU, {0xAA, 0x63, 0x00, 0x80, 0xC7, 0x44, 0x52, 0x8D}}},
    {"IAMStats", {0xbc9bcf80U, 0xdcd2U, 0x11d2U, {0xab, 0xf6, 0x00, 0xa0, 0xc9, 0x05, 0xf3, 0x75}}},
    {"IBasicAudio", {0x56a868b3U, 0x0ad4U, 0x11ceU, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}}},
    {"IBasicVideo", {0x56a868b5U, 0x0ad4U, 0x11ceU, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}}},
    {"IBasicVideo2", {0x329bb360U, 0xf6eaU, 0x11d1U, {0x90, 0x38, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x98}}},
    {"IFilterChain", {0xDCFBDCF6U, 0x0DC2U, 0x45f5U, {0x9A, 0xB2, 0x7C, 0x33, 0x0E, 0xA0, 0x9C, 0x29}}},
    {"IFilterGraph", {0x56a8689fU, 0x0ad4U, 0x11ceU, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}}},
    {"IFilterGraph2", {0x36b73882U, 0xc2c8U, 0x11cfU, {0x8b, 0x46, 0x00, 0x80, 0x5f, 0x6c, 0xef, 0x60}}},
    {"IFilterGraph3", {0xaaf38154U, 0xb80bU, 0x422fU, {0x91, 0xe6, 0xb6, 0x64, 0x67, 0x50, 0x9a, 0x07}}},
    {"IFilterMapper", {0x56a868a3U, 0x0ad4U, 0x11ceU, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}}},
    {"IFilterMapper2", {0xb79bb0b0U, 0x33c1U, 0x11d1U, {0xab, 0xe1, 0x00, 0xa0, 0xc9, 0x05, 0xf3, 0x75}}},
    {"IFilterMapper3", {0xb79bb0b1U, 0x33c1U, 0x11d1U, {0xab, 0xe1, 0x00, 0xa0, 0xc9, 0x05, 0xf3, 0x75}}},
    {"IGraphBuilder", {0x56a868a9U, 0x0ad4U, 0x11ceU, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}}},
    {"IGraphConfig", {0x03A1EB8EU, 0x32BFU, 0x4245U, {0x85, 0x02, 0x11, 0x4D, 0x08, 0xA9, 0xCB, 0x88}}},
    {"IGraphVersion", {0x56a868abU, 0x0ad4U, 0x11ceU, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}}},
    {"IMarshal", {0x00000003U, 0x0000U, 0x0000U, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}}},
    {"IMediaControl", {0x56a868b1U, 0x0ad4U, 0x11ceU, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}}},
    {"IMediaEvent", {0x56a868b6U, 0x0ad4U, 0x11ceU, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}}},
    {"IMediaEventEx", {0x56a868c0U, 0x0ad4U, 0x11ceU, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}}},
    {"IMediaEventSink", {0x56a868a2U, 0x0ad4U, 0x11ceU, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}}},
    {"IMediaFilter", {0x56a86899U, 0x0ad4U, 0x11ceU, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}}},
    {"IMediaPosition", {0x56a868b2U, 0x0ad4U, 0x11ceU, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}}},
    {"IMediaSeeking", {0x36b73880U, 0xc2c8U, 0x11cfU, {0x8b, 0x46, 0x00, 0x80, 0x5f, 0x6c, 0xef, 0x60}}},
    {"IObjectWithSite", {0xFC4801A3U, 0x2BA9U, 0x11CFU, {0xA2, 0x29, 0x00, 0xAA, 0x00, 0x3D, 0x73, 0x52}}},
    {"IPersist", {0x0000010cU, 0x0000U, 0x0000U, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}}},
    {"IPersistStream", {0x00000109U, 0x0000U, 0x0000U, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}}},
    {"IQueueCommand", {0x56a868b7U, 0x0ad4U, 0x11ceU, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}}},
    {"IRegisterServiceProvider", {0x7B3A2F01U, 0x0751U, 0x48DDU, {0xB5, 0x56, 0x00, 0x47, 0x85, 0x17, 0x1C, 0x54}}},
    {"IResourceManager", {0x56a868acU, 0x0ad4U, 0x11ceU, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}}},
    {"IServiceProvider", {0x6d5140c1U, 0x7436U, 0x11ceU, {0x80, 0x34, 0x00, 0xaa, 0x00, 0x60, 0x09, 0xfa}}},
    {"IVideoFrameStep", {0xe46a9787U, 0x2b71U, 0x444dU, {0xa4, 0xb5, 0x1f, 0xab, 0x7b, 0x70, 0x8d, 0x6a}}},
    {"IVideoWindow", {0x56a868b4U, 0x0ad4U, 0x11ceU, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}}},
};

std::string oracle_file(const char* name, bool x64) {
    std::string path = __FILE__;
    path = path.substr(0, path.rfind("/winapi/ole32/")) + "/oracle_data/" + name +
           (x64 ? "64.expected" : "32.expected");
    return path;
}

std::vector<std::string> oracle_lines(const char* name, bool x64) {
    std::ifstream in(oracle_file(name, x64));
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    EXPECT_FALSE(lines.empty()) << oracle_file(name, x64);
    return lines;
}

/// The first line of the nothread=0 graph section (or the aggregation
/// section) starting with `key ` / `key=`.
std::string expected(bool x64, const std::string& key) {
    for (const std::string& line : oracle_lines("dshow_graph_ext_probe", x64)) {
        if (line.rfind(key + " ", 0) == 0) return line;
    }
    ADD_FAILURE() << "no oracle line " << key;
    return {};
}

std::string hr_line(const std::string& tag, u32 hr) {
    char b[96];
    std::snprintf(b, sizeof(b), "%s hr=0x%08x", tag.c_str(), hr);
    return b;
}

constexpr Guid kIidUnknown{0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};

const Guid& iid_of(const char* name) {
    for (const NamedIid& e : kCensus) {
        if (std::string(e.name) == name) return e.iid;
    }
    ADD_FAILURE() << name;
    return kCensus[0].iid;
}

} // namespace

class FilterGraphExtTest : public FilterGraphBitnessTest {
protected:
    static constexpr GuestAddr OUTER_OBJ = DATA_BASE + 0x3000;
    static constexpr GuestAddr OUTER_VTBL = DATA_BASE + 0x3010;
    static constexpr GuestAddr OUTER_FN = 0x00600000;  // QI, AddRef, Release
    static constexpr GuestAddr SITE_OBJ = DATA_BASE + 0x3100;
    static constexpr GuestAddr SCRATCH = DATA_BASE + 0x4000;

    struct Outer { long refs = 1, qi = 0, addref = 0, release = 0; GuestAddr inner = 0; } outer_;
    struct Plain { long refs = 1; } site_;

    void SetUp() override {
        FilterGraphBitnessTest::SetUp();
        wptr(OUTER_OBJ, OUTER_VTBL);
        wptr(SITE_OBJ, OUTER_VTBL + 0x40);
        for (u32 i = 0; i < 3; ++i) {
            wptr(OUTER_VTBL + i * ps(), OUTER_FN + i * 0x10);
            wptr(OUTER_VTBL + 0x40 + i * ps(), OUTER_FN + 0x100 + i * 0x10);
        }
        // Guest calls: the fake outer / site objects, else a registered
        // ole32 thunk (the graph calling its own helpers' interfaces).
        mgr_.set_guest_call([this](GuestAddr fn, const u64* args, usize count, bool) -> u64 {
            if (fn >= OUTER_FN && fn < OUTER_FN + 0x30) {
                const u32 slot = (fn - OUTER_FN) / 0x10;
                if (slot == 1) { ++outer_.addref; return ++outer_.refs; }
                if (slot == 2) { ++outer_.release; return --outer_.refs; }
                ++outer_.qi;
                Guid iid{};
                (void)memory_.read_bytes(static_cast<GuestAddr>(args[1]), reinterpret_cast<Byte*>(&iid), 16);
                if (iid == kIidUnknown) { wptr(static_cast<GuestAddr>(args[2]), OUTER_OBJ); ++outer_.refs; return 0; }
                return call_thunk("Vitreo_FilterGraph_Inner_QueryInterface", {outer_.inner, args[1], args[2]});
            }
            if (fn >= OUTER_FN + 0x100 && fn < OUTER_FN + 0x130) {
                const u32 slot = (fn - OUTER_FN - 0x100) / 0x10;
                if (slot == 1) return ++site_.refs;
                if (slot == 2) return --site_.refs;
                Guid iid{};
                (void)memory_.read_bytes(static_cast<GuestAddr>(args[1]), reinterpret_cast<Byte*>(&iid), 16);
                if (iid == kIidUnknown) { wptr(static_cast<GuestAddr>(args[2]), SITE_OBJ); ++site_.refs; return 0; }
                wptr(static_cast<GuestAddr>(args[2]), 0);
                return 0x80004002u;
            }
            if (registry_.is_in_thunk_region(fn)) {
                std::vector<u64> a(args, args + count);
                return run_thunk(fn, a);
            }
            ADD_FAILURE() << "unexpected guest call 0x" << std::hex << fn;
            return 0x80004005u;
        });
    }

    u64 run_thunk(GuestAddr fn, const std::vector<u64>& a) {
        const cpu::CpuState saved = cpu_;
        const GuestAddr frame = STACK_BASE + 0x800;  // a separate frame
        cpu_.set_sp(frame);
        for (usize i = 0; i < a.size(); ++i) {
            if (!x64_) (void)memory_.write_u32(frame + 4 + 4 * static_cast<GuestAddr>(i), static_cast<u32>(a[i]));
            else if (i == 0) cpu_.gpr.rcx = a[i];
            else if (i == 1) cpu_.gpr.rdx = a[i];
            else if (i == 2) cpu_.gpr.r8 = a[i];
            else if (i == 3) cpu_.gpr.r9 = a[i];
            else (void)memory_.write_u64(frame + 0x28 + 8 * static_cast<GuestAddr>(i - 4), a[i]);
        }
        auto handler = registry_.resolve_handler(fn);
        EXPECT_TRUE(handler.is_ok());
        auto m = make_marshaler();
        if (handler.is_ok()) (*handler.value())(m);
        const u64 rax = x64_ ? cpu_.gpr.rax : (cpu_.gpr.rax & 0xFFFFFFFFu);
        cpu_ = saved;
        return rax;
    }
    u32 call_thunk(std::string_view name, std::initializer_list<u64> args) {
        return static_cast<u32>(run_thunk(thunk(name), std::vector<u64>(args)));
    }
    /// Call vtable slot `slot` of interface `obj` through its guest vtable.
    u32 vcall(GuestAddr obj, u32 slot, std::initializer_list<u64> rest) {
        const GuestAddr fn = static_cast<GuestAddr>(ptr(static_cast<GuestAddr>(ptr(obj)) + slot * ps()));
        std::vector<u64> a{obj};
        a.insert(a.end(), rest.begin(), rest.end());
        return static_cast<u32>(run_thunk(fn, a));
    }
    GuestAddr query(GuestAddr obj, const Guid& iid, u32* hr_out = nullptr) {
        write_guid(SCRATCH, iid);
        wptr(SCRATCH + 0x20, 0x1111);
        const u32 hr = vcall(obj, 0, {SCRATCH, SCRATCH + 0x20});
        if (hr_out) *hr_out = hr;
        return static_cast<GuestAddr>(ptr(SCRATCH + 0x20));
    }
    GuestAddr create_unknown() { return create_graph(kIidUnknown); }
};

TEST_P(FilterGraphExtTest, QueryInterfaceCensusAndIdentities) {
    // Every census interface answers, and pointers are equal exactly where
    // the census letters are equal.
    const GuestAddr graph = create_unknown();
    ASSERT_NE(graph, 0u);
    std::map<std::string, GuestAddr> by_letter;
    for (const std::string& line : oracle_lines("dshow_qi_census_probe", x64_)) {
        std::istringstream words(line);
        std::string cls, name, hr, id;
        words >> cls >> name >> hr >> id;
        if (cls != "FilterGraph") continue;
        u32 got_hr = 0;
        const GuestAddr p = query(graph, iid_of(name.c_str()), &got_hr);
        EXPECT_EQ(hr_line(name, got_hr), name + " " + hr) << name;
        EXPECT_NE(p, 0u) << name;
        const std::string letter = id.substr(3);
        if (letter == "A") {
            // id=A is the IUnknown the census created through.
            EXPECT_EQ(p, graph) << name;
        } else if (by_letter.count(letter) != 0) {
            EXPECT_EQ(p, by_letter[letter]) << name;
        } else {
            for (const auto& [l, q] : by_letter) EXPECT_NE(p, q) << name << " vs " << l;
            by_letter[letter] = p;
        }
        (void)vcall(p, 2, {});
    }
    EXPECT_GE(by_letter.size(), 25u);
    EXPECT_EQ(vcall(graph, 2, {}), 0u);
}

TEST_P(FilterGraphExtTest, AggregationRulesMatchWindows) {
    write_guid(CLSID_ADDR, CLSID_FILTERGRAPH);
    write_guid(IID_ADDR, IID_IGRAPHBUILDER);
    wptr(OUT_ADDR, 1);
    put_args({CLSID_ADDR, OUTER_OBJ, 1, IID_ADDR, OUT_ADDR});
    {
        auto m = make_marshaler();
        const u32 hr = mgr_.co_create_instance(m);
        char b[96];
        std::snprintf(b, sizeof(b), "agg_non_iunknown hr=0x%08x ppv_null=%d", hr, ptr(OUT_ADDR) == 0);
        EXPECT_EQ(std::string(b), expected(x64_, "agg_non_iunknown"));
    }
    write_guid(IID_ADDR, kIidUnknown);
    put_args({CLSID_ADDR, OUTER_OBJ, 1, IID_ADDR, OUT_ADDR});
    auto m = make_marshaler();
    const u32 hr = mgr_.co_create_instance(m);
    const GuestAddr inner = static_cast<GuestAddr>(ptr(OUT_ADDR));
    outer_.inner = inner;
    char b[160];
    std::snprintf(b, sizeof(b), "agg_iunknown hr=0x%08x outer_refs=%ld qi=%ld addref=%ld release=%ld", hr,
                  outer_.refs, outer_.qi, outer_.addref, outer_.release);
    EXPECT_EQ(std::string(b), expected(x64_, "agg_iunknown"));
    long a0 = outer_.addref;
    u32 qhr = 0;
    const GuestAddr gb = query(inner, IID_IGRAPHBUILDER, &qhr);
    std::snprintf(b, sizeof(b), "inner_qi_gb hr=0x%08x outer_addref_delta=%ld same_as_inner=%d", qhr,
                  outer_.addref - a0, gb == inner);
    EXPECT_EQ(std::string(b), expected(x64_, "inner_qi_gb"));
    long q0 = outer_.qi;
    const GuestAddr mc = query(gb, IID_IMEDIACONTROL, &qhr);
    std::snprintf(b, sizeof(b), "iface_qi_delegates hr=0x%08x outer_qi_delta=%ld", qhr, outer_.qi - q0);
    EXPECT_EQ(std::string(b), expected(x64_, "iface_qi_delegates"));
    long r0 = outer_.release;
    const u32 rc = vcall(gb, 2, {});
    std::snprintf(b, sizeof(b), "iface_release outer_release_delta=%ld ret=%u", outer_.release - r0, rc);
    EXPECT_EQ(std::string(b), expected(x64_, "iface_release"));
    if (mc) (void)vcall(mc, 2, {});
    const GuestAddr again = query(inner, kIidUnknown, &qhr);
    std::snprintf(b, sizeof(b), "inner_qi_iunknown hr=0x%08x same=%d", qhr, again == inner);
    EXPECT_EQ(std::string(b), expected(x64_, "inner_qi_iunknown"));
    EXPECT_EQ(vcall(inner, 2, {}), 1u);  // inner_release1=1
    EXPECT_EQ(vcall(inner, 2, {}), 0u);  // inner_release2=0
}

TEST_P(FilterGraphExtTest, EmptyGraphMethodsMatchWindows) {
    const GuestAddr graph = create_unknown();
    const GuestAddr mf = query(graph, iid_of("IMediaFilter"));
    const GuestAddr fg2 = query(graph, iid_of("IFilterGraph2"));
    const GuestAddr bv2 = query(graph, iid_of("IBasicVideo2"));
    const GuestAddr vfs = query(graph, iid_of("IVideoFrameStep"));
    const GuestAddr ows = query(graph, iid_of("IObjectWithSite"));
    const GuestAddr gst = query(graph, iid_of("IAMGraphStreams"));
    const GuestAddr op = query(graph, iid_of("IAMOpenProgress"));
    const GuestAddr fc = query(graph, iid_of("IFilterChain"));
    const GuestAddr gc = query(graph, iid_of("IGraphConfig"));
    const GuestAddr gv = query(graph, iid_of("IGraphVersion"));
    const GuestAddr psm = query(graph, iid_of("IPersistStream"));
    const GuestAddr rsp = query(graph, iid_of("IRegisterServiceProvider"));
    const GuestAddr sp = query(graph, iid_of("IServiceProvider"));
    const GuestAddr rm = query(graph, iid_of("IResourceManager"));
    const GuestAddr A = SCRATCH + 0x100, B = SCRATCH + 0x110;
    const auto check = [&](const char* tag, u32 hr) { EXPECT_EQ(hr_line(tag, hr), expected(x64_, tag)); };

    // IMediaFilter
    check("mf_getclassid", vcall(mf, 3, {A}));
    {
        Guid cls{};
        (void)memory_.read_bytes(A, reinterpret_cast<Byte*>(&cls), 16);
        EXPECT_EQ(cls, CLSID_FILTERGRAPH);  // mf_clsid
    }
    wptr(A, 7);
    EXPECT_EQ(hr_line("mf_getstate", vcall(mf, 7, {0, A})) + " state=" + std::to_string(memory_.read_u32(A).value_or(9)),
              expected(x64_, "mf_getstate"));
    check("mf_getstate_null", vcall(mf, 7, {0, 0}));
    wptr(A, 1);
    EXPECT_EQ(hr_line("mf_getsync_initial", vcall(mf, 9, {A})) + " null=" + std::to_string(ptr(A) == 0),
              expected(x64_, "mf_getsync_initial"));
    const u32 set_null = vcall(mf, 8, {0});
    wptr(A, 1);
    const u32 get_after = vcall(mf, 9, {A});
    char b[160];
    std::snprintf(b, sizeof(b), "mf_setsync_null hr=0x%08x get=0x%08x null=%d", set_null, get_after, ptr(A) == 0);
    EXPECT_EQ(std::string(b), expected(x64_, "mf_setsync_null"));

    // State changes on an empty graph (mf_pause / mf_run / mf_stop).
    for (const auto& [tag, slot, want] : {std::tuple<const char*, u32, u32>{"mf_pause", 5u, 1u},
                                          {"mf_run", 6u, 2u}, {"mf_stop", 4u, 0u}}) {
        const u32 hr = x64_ || slot != 6 ? vcall(mf, slot, {0}) : vcall(mf, slot, {0, 0});
        (void)memory_.write_u32(A, 7);
        const u32 state_hr = vcall(mf, 7, {0, A});
        std::snprintf(b, sizeof(b), "%s hr=0x%08x state_hr=0x%08x state=%u", tag, hr, state_hr,
                      memory_.read_u32(A).value_or(9));
        EXPECT_EQ(std::string(b), expected(x64_, tag));
        (void)want;
    }

    // IFilterGraph2 / IBasicVideo2
    check("fg2_reconnectex_null", vcall(fg2, 19, {0, 0}));
    check("fg2_renderex_null", vcall(fg2, 20, {0, 0, 0}));
    check("fg2_renderex_badflag", vcall(fg2, 20, {0, 2, 0}));
    check("fg2_renderex_reserved", vcall(fg2, 20, {0, 1, 1}));
    check("fg3_setsyncex_null", vcall(fg2, 21, {0, 0, 0}));
    wptr(A, 7); wptr(B, 7);
    (void)memory_.write_u32(A, 7); (void)memory_.write_u32(B, 7);
    EXPECT_EQ(hr_line("bv2_aspect", vcall(bv2, 39, {A, B})) + " x=7 y=7", expected(x64_, "bv2_aspect"));

    // IVideoFrameStep
    check("vfs_canstep0", vcall(vfs, 4, {0, 0}));
    check("vfs_canstep1", vcall(vfs, 4, {1, 0}));
    check("vfs_step1", vcall(vfs, 3, {1, 0}));
    check("vfs_cancel", vcall(vfs, 5, {}));

    // IObjectWithSite: the site is not AddRef'd
    wptr(A, 0x1234);
    write_guid(B, kIidUnknown);
    EXPECT_EQ(hr_line("ows_getsite_initial", vcall(ows, 4, {B, A})) + " null=" + std::to_string(ptr(A) == 0),
              expected(x64_, "ows_getsite_initial"));
    const u32 set_hr = vcall(ows, 3, {SITE_OBJ});
    std::snprintf(b, sizeof(b), "ows_setsite hr=0x%08x plain_refs=%ld", set_hr, site_.refs);
    EXPECT_EQ(std::string(b), expected(x64_, "ows_setsite"));
    const u32 get_hr = vcall(ows, 4, {B, A});
    std::snprintf(b, sizeof(b), "ows_getsite hr=0x%08x same=%d plain_refs=%ld", get_hr, ptr(A) == SITE_OBJ, site_.refs);
    EXPECT_EQ(std::string(b), expected(x64_, "ows_getsite"));
    --site_.refs;
    const u32 clear_hr = vcall(ows, 3, {0});
    std::snprintf(b, sizeof(b), "ows_setsite_null hr=0x%08x plain_refs=%ld", clear_hr, site_.refs);
    EXPECT_EQ(std::string(b), expected(x64_, "ows_setsite_null"));

    // IAMGraphStreams
    check("gst_sync_true", vcall(gst, 4, {1}));
    check("gst_sync_false", vcall(gst, 4, {0}));
    check("gst_latency", x64_ ? vcall(gst, 5, {1000000}) : vcall(gst, 5, {1000000, 0}));

    // IAMOpenProgress: zeroed outputs
    (void)memory_.write_u64(A, 7); (void)memory_.write_u64(B, 7);
    std::snprintf(b, sizeof(b), "op_query hr=0x%08x", vcall(op, 3, {A, B}));
    EXPECT_EQ(std::string(b) + " total=" + std::to_string(memory_.read_u64(A).value_or(9)) + " current=" +
                  std::to_string(memory_.read_u64(B).value_or(9)),
              expected(x64_, "op_query"));
    check("op_abort", vcall(op, 4, {}));

    // IFilterChain on a stopped graph
    check("fc_start_null", vcall(fc, 3, {0, 0}));
    check("fc_pause_null", vcall(fc, 4, {0, 0}));
    check("fc_stop_null", vcall(fc, 5, {0, 0}));
    check("fc_remove_null", vcall(fc, 6, {0, 0}));

    // IGraphConfig
    (void)memory_.write_u64(A, 7);
    EXPECT_EQ(hr_line("gc_starttime", vcall(gc, 8, {A})) + " t=" + std::to_string(memory_.read_u64(A).value_or(9)),
              expected(x64_, "gc_starttime"));
    check("gc_getflags_null", vcall(gc, 11, {0, A}));
    check("gc_setflags_null", vcall(gc, 10, {0, 1}));
    check("gc_remove_cache_null", vcall(gc, 7, {0}));
    check("gc_reconnect_null", vcall(gc, 3, {0, 0, 0, 0, 0, 0}));
    check("gc_removeex_null", vcall(gc, 12, {0, 0}));
    wptr(A, 0);
    EXPECT_EQ(vcall(gc, 6, {A}), 0u);  // gc_enumcache hr=0 nonnull=1
    const GuestAddr en = static_cast<GuestAddr>(ptr(A));
    ASSERT_NE(en, 0u);
    (void)memory_.write_u32(B, 9);
    EXPECT_EQ(hr_line("gc_enumcache_next", vcall(en, 3, {1, A, B})) + " n=" + std::to_string(memory_.read_u32(B).value_or(9)),
              expected(x64_, "gc_enumcache_next"));
    EXPECT_EQ(vcall(en, 2, {}), 0u);

    // IGraphVersion: 0 for a new graph
    (void)memory_.write_u32(A, 99);
    EXPECT_EQ(vcall(gv, 3, {A}), 0u);
    EXPECT_EQ(memory_.read_u32(A).value_or(9), 0u);  // gv versions v0=0
    EXPECT_EQ(vcall(gv, 3, {0}), 0x80004003u);          // null=0x80004003

    // IPersistStream identity facts
    check("ps_getclassid", vcall(psm, 3, {A}));
    check("ps_isdirty", vcall(psm, 4, {}));

    // Services
    write_guid(B, Guid{0x12345678u, 0x1111u, 0x2222u, {0x33, 0x33, 1, 2, 3, 4, 5, 6}});
    write_guid(SCRATCH + 0x200, kIidUnknown);
    wptr(A, 1);
    EXPECT_EQ(hr_line("sp_query_unregistered", vcall(sp, 3, {B, SCRATCH + 0x200, A})) + " null=" +
                  std::to_string(ptr(A) == 0),
              expected(x64_, "sp_query_unregistered"));
    const u32 reg = vcall(rsp, 3, {B, SITE_OBJ});
    std::snprintf(b, sizeof(b), "rsp_register hr=0x%08x refs=%ld", reg, site_.refs);
    EXPECT_EQ(std::string(b), expected(x64_, "rsp_register"));
    const u32 reg2 = vcall(rsp, 3, {B, SITE_OBJ});
    std::snprintf(b, sizeof(b), "rsp_register_twice hr=0x%08x refs=%ld", reg2, site_.refs);
    EXPECT_EQ(std::string(b), expected(x64_, "rsp_register_twice"));
    const u32 q = vcall(sp, 3, {B, SCRATCH + 0x200, A});
    std::snprintf(b, sizeof(b), "sp_query hr=0x%08x same=%d refs=%ld", q, ptr(A) == SITE_OBJ, site_.refs);
    EXPECT_EQ(std::string(b), expected(x64_, "sp_query"));
    --site_.refs;
    const u32 unreg = vcall(rsp, 3, {B, 0});
    std::snprintf(b, sizeof(b), "rsp_unregister hr=0x%08x refs=%ld", unreg, site_.refs);
    EXPECT_EQ(std::string(b), expected(x64_, "rsp_unregister"));
    check("rsp_unregister_again", vcall(rsp, 3, {B, 0}));
    check("sp_query_after_unregister", vcall(sp, 3, {B, SCRATCH + 0x200, A}));

    // IResourceManager
    (void)memory_.write_u32(A, static_cast<u32>(-7));
    EXPECT_EQ(hr_line("rm_register", vcall(rm, 3, {0, 2, A})) + " token=-7", expected(x64_, "rm_register"));
    check("rm_setfocus", vcall(rm, 9, {0}));
    check("rm_releasefocus", vcall(rm, 10, {0}));
    check("rm_request", vcall(rm, 5, {0, 0, 0}));
    check("rm_notifyacquire", vcall(rm, 6, {0, 0, 0}));
    check("rm_notifyrelease", vcall(rm, 7, {0, 0, 0}));
    check("rm_cancel", vcall(rm, 8, {0, 0}));

    for (GuestAddr p : {mf, fg2, bv2, vfs, ows, gst, op, fc, gc, gv, psm, rsp, sp, rm}) (void)vcall(p, 2, {});
    EXPECT_EQ(vcall(graph, 2, {}), 0u);
}

TEST_P(FilterGraphExtTest, StatsAreProcessWideWithSampleStatistics) {
    const GuestAddr graph = create_unknown();
    const GuestAddr st = query(graph, iid_of("IAMStats"));
    const GuestAddr A = SCRATCH + 0x100;
    // A BSTR is a length-prefixed string; the allocator is not installed in
    // this fixture, so pass names as plain guest strings.
    const GuestAddr name = SCRATCH + 0x204;
    put_wide(name, x64_ ? u"vitreo-test-stat-64" : u"vitreo-test-stat-32");
    (void)memory_.write_u32(A, 7);
    EXPECT_EQ(vcall(st, 11, {name, 0, A}), 0x80070490u);  // stats_getindex_nocreate
    EXPECT_EQ(vcall(st, 11, {name, 1, A}), 0u);            // stats_getindex_create
    const u32 index = memory_.read_u32(A).value_or(99);
    const auto add = [&](double v) {
        u64 bits = 0;
        std::memcpy(&bits, &v, 8);
        if (x64_) {
            // AddValue(this, long, double): the double travels in XMM2.
            const GuestAddr fn = static_cast<GuestAddr>(ptr(static_cast<GuestAddr>(ptr(st)) + 12 * ps()));
            const cpu::CpuState saved = cpu_;
            put_args({st, index, bits}, 2);
            auto m = make_marshaler();
            auto h = registry_.resolve_handler(fn);
            (*h.value())(m);
            const u32 hr = static_cast<u32>(cpu_.gpr.rax);
            cpu_ = saved;
            return hr;
        }
        return vcall(st, 12, {index, bits & 0xFFFFFFFFu, bits >> 32});
    };
    EXPECT_EQ(add(2.0), 0u);
    EXPECT_EQ(add(4.0), 0u);
    const GuestAddr out = SCRATCH + 0x300;
    // GetValueByIndex(index, NULL name, &count, &last, &avg, &sd, &min, &max)
    EXPECT_EQ(vcall(st, 9, {index, 0, out, out + 8, out + 16, out + 24, out + 32, out + 40}), 0u);
    const auto f64 = [&](GuestAddr at) {
        const u64 bits = memory_.read_u64(at).value_or(0);
        double d = 0;
        std::memcpy(&d, &bits, 8);
        return d;
    };
    char b[200];
    std::snprintf(b, sizeof(b), "count=%u last=%g avg=%g sd=%g min=%g max=%g", memory_.read_u32(out).value_or(0),
                  f64(out + 8), f64(out + 16), f64(out + 24), f64(out + 32), f64(out + 40));
    const std::string line = expected(x64_, "stats_byindex");
    EXPECT_EQ(std::string(b), line.substr(line.find("count=")));
    EXPECT_EQ(vcall(st, 9, {999, 0, out, out + 8, out + 16, out + 24, out + 32, out + 40}),
              0x80070057u);  // stats_byindex_bad
    EXPECT_EQ(vcall(st, 7, {}), 0u);  // stats_reset
    EXPECT_EQ(vcall(st, 9, {index, 0, out, out + 8, out + 16, out + 24, out + 32, out + 40}), 0u);
    std::snprintf(b, sizeof(b), "count=%u last=%g avg=%g sd=%g min=%g max=%g", memory_.read_u32(out).value_or(9),
                  f64(out + 8), f64(out + 16), f64(out + 24), f64(out + 32), f64(out + 40));
    const std::string reset = expected(x64_, "stats_reset_values");
    EXPECT_EQ(std::string(b), reset.substr(reset.find("count=")));
    // A second graph sees the same entry (process-wide).
    const GuestAddr graph2 = create_unknown();
    const GuestAddr st2 = query(graph2, iid_of("IAMStats"));
    EXPECT_EQ(vcall(st2, 11, {name, 0, A}), 0u);
    EXPECT_EQ(memory_.read_u32(A).value_or(99), index);
    (void)vcall(st2, 2, {});
    (void)vcall(graph2, 2, {});
    (void)vcall(st, 2, {});
    EXPECT_EQ(vcall(graph, 2, {}), 0u);
}

INSTANTIATE_TEST_SUITE_P(Bitness, FilterGraphExtTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });
