// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_com_dshow_vmr9.cpp
/// @brief CLSID_SeekingPassThru (dshow_passthru.cpp) and the Video Mixing
/// Renderer 9 filter object (dshow_vmr9.cpp), x86 and x64.
///
/// SeekingPassThru expectations come from
/// tests/oracle_data/seeking_passthru_probe{32,64}.expected (Windows 11, read
/// from the file). The VMR-9 cannot be created on the GPU-less oracle VM
/// (vmr9_probe: VFW_E_DDRAW_CAPS_NOT_SUITABLE), so its expectations are the
/// Learn contract: four "VMR Input<n>" pins by default, IVMRFilterConfig9's
/// rendering-mode rules, and aggregation through IUnknown only.

#include "com_test_common.hpp"
#include "com_test_filter_graph_fixture.hpp"

#include <fstream>
#include <string>
#include <vector>

namespace {

constexpr Guid kIidUnknown{0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kClsidSeekingPassThru{0x060AF76Cu, 0x68DDu, 0x11D0u, {0x8F, 0xC1, 0x00, 0xC0, 0x4F, 0xD9, 0x18, 0x9D}};
constexpr Guid kIidSeekingPassThru{0x36B73883u, 0xC2C8u, 0x11CFu, {0x8B, 0x46, 0x00, 0x80, 0x5F, 0x6C, 0xEF, 0x60}};
constexpr Guid kIidMediaSeeking{0x36B73880u, 0xC2C8u, 0x11CFu, {0x8B, 0x46, 0x00, 0x80, 0x5F, 0x6C, 0xEF, 0x60}};
constexpr Guid kIidMediaPosition{0x56A868B2u, 0x0AD4u, 0x11CEu, {0xB0, 0x3A, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70}};
constexpr Guid kIidDispatch{0x00020400u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid kIidMediaFilter{0x56A86899u, 0x0AD4u, 0x11CEu, {0xB0, 0x3A, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70}};
constexpr Guid kClsidVmr9{0x51B4ABF3u, 0x748Fu, 0x4E3Bu, {0xA2, 0x76, 0xC8, 0x28, 0x33, 0x0E, 0x92, 0x6A}};
constexpr Guid kIidBaseFilter{0x56A86895u, 0x0AD4u, 0x11CEu, {0xB0, 0x3A, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70}};
constexpr Guid kIidFilterConfig9{0x5A804648u, 0x4F66u, 0x4867u, {0x9C, 0x43, 0x4F, 0x5C, 0x82, 0x2C, 0xF1, 0xB8}};

constexpr u32 kENoInterface = 0x80004002u;
constexpr u32 kEFail = 0x80004005u;
constexpr u32 kEPointer = 0x80004003u;
constexpr u32 kENotImpl = 0x80004001u;
constexpr u32 kEInvalidArg = 0x80070057u;
constexpr u32 kNotConnected = 0x80040209u;  // VFW_E_NOT_CONNECTED

std::string oracle_value(bool x64, const std::string& key) {
    std::string path = __FILE__;
    path = path.substr(0, path.rfind("/winapi/ole32/")) + "/oracle_data/seeking_passthru_probe" +
           (x64 ? "64" : "32") + ".expected";
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind(key, 0) == 0 && line.size() > key.size() &&
            (line[key.size()] == ' ' || line[key.size()] == '=')) {
            return line.substr(key.size() + 1);
        }
    }
    ADD_FAILURE() << "no oracle line " << key << " in " << path;
    return {};
}

u32 oracle_hr(bool x64, const std::string& key) {
    const std::string v = oracle_value(x64, key);  // "hr=0x........"
    return v.size() > 3 ? static_cast<u32>(std::stoul(v.substr(3), nullptr, 16)) : 0xFFFFFFFFu;
}

} // namespace

class DShowVmr9Test : public FilterGraphBitnessTest {
protected:
    static constexpr GuestAddr SCRATCH = DATA_BASE + 0x4000;
    static constexpr GuestAddr OUTER_OBJ = DATA_BASE + 0x3000;
    static constexpr GuestAddr OUTER_VTBL = DATA_BASE + 0x3010;
    static constexpr GuestAddr OUTER_FN = 0x00600000;

    u32 pin_dir_ = 0;  // PINDIR_INPUT
    long outer_refs_ = 1;
    GuestAddr outer_inner_ = 0;

    void SetUp() override {
        FilterGraphBitnessTest::SetUp();
        wptr(OUTER_OBJ, OUTER_VTBL);
        for (u32 i = 0; i < 3; ++i) wptr(OUTER_VTBL + i * ps(), OUTER_FN + i * 0x10);
        mgr_.set_guest_call([this](GuestAddr fn, const u64* args, usize count, bool) -> u64 {
            if (fn >= OUTER_FN && fn < OUTER_FN + 0x30) {
                const u32 slot = (fn - OUTER_FN) / 0x10;
                if (slot == 1) return static_cast<u64>(++outer_refs_);
                if (slot == 2) return static_cast<u64>(--outer_refs_);
                Guid iid{};
                (void)memory_.read_bytes(static_cast<GuestAddr>(args[1]), reinterpret_cast<Byte*>(&iid), 16);
                if (iid == kIidUnknown) {
                    wptr(static_cast<GuestAddr>(args[2]), OUTER_OBJ);
                    ++outer_refs_;
                    return 0;
                }
                std::vector<u64> a{outer_inner_, args[1], args[2]};
                return run_thunk(static_cast<GuestAddr>(ptr(static_cast<GuestAddr>(ptr(outer_inner_)))), a);
            }
            if (fn >= FILTER_FN && fn < FILTER_FN + 20 * 0x10) {
                // filter_obj(0) stands in for a guest input/output pin.
                const u32 slot = (fn - FILTER_FN) / 0x10;
                if (slot == 1) return static_cast<u64>(++filters_[0].refs);
                if (slot == 2) return static_cast<u64>(--filters_[0].refs);
                if (slot == 0) {
                    wptr(static_cast<GuestAddr>(args[2]), 0);
                    return kENoInterface;
                }
                if (slot == 6) {  // ConnectedTo
                    wptr(static_cast<GuestAddr>(args[1]), 0);
                    return kNotConnected;
                }
                if (slot == 9) {  // QueryDirection
                    (void)memory_.write_u32(static_cast<GuestAddr>(args[1]), pin_dir_);
                    return 0;
                }
                return kENotImpl;
            }
            if (registry_.is_in_thunk_region(fn)) {
                std::vector<u64> a(args, args + count);
                return run_thunk(fn, a);
            }
            ADD_FAILURE() << "unexpected guest call 0x" << std::hex << fn;
            return kEFail;
        });
    }

    u64 run_thunk(GuestAddr fn, const std::vector<u64>& a) {
        const cpu::CpuState saved = cpu_;
        const GuestAddr frame = STACK_BASE + 0x800;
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
    u32 vcall(GuestAddr obj, u32 slot, std::vector<u64> rest = {}) {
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
    /// CoCreateInstance(clsid, outer, CLSCTX_INPROC_SERVER, iid, &out).
    u32 create(const Guid& clsid, GuestAddr outer, const Guid& iid, GuestAddr& out) {
        write_guid(CLSID_ADDR, clsid);
        write_guid(IID_ADDR, iid);
        (void)memory_.write_u64(OUT_ADDR, 0xCAFEBABECAFEBABEull);
        put_args({CLSID_ADDR, outer, 1, IID_ADDR, OUT_ADDR});
        auto m = make_marshaler();
        const u32 hr = static_cast<u32>(mgr_.co_create_instance(m));
        out = static_cast<GuestAddr>(ptr(OUT_ADDR));
        return hr;
    }
};

TEST_P(DShowVmr9Test, SeekingPassThruInitAndInterfacesMatchWindows) {
    for (const int rendering : {0, 1}) {
        SCOPED_TRACE(rendering);
        GuestAddr spt = 0;
        ASSERT_EQ(create(kClsidSeekingPassThru, 0, kIidSeekingPassThru, spt), 0u);
        ASSERT_NE(spt, 0u);
        u32 hr = 0;
        const struct { const char* name; const Guid* iid; } probes[] = {
            {"ISeekingPassThru", &kIidSeekingPassThru}, {"IMediaSeeking", &kIidMediaSeeking},
            {"IMediaPosition", &kIidMediaPosition},     {"IDispatch", &kIidDispatch},
            {"IMediaFilter", &kIidMediaFilter}};
        for (const auto& p : probes) {
            const GuestAddr got = query(spt, *p.iid, &hr);
            EXPECT_EQ(hr, oracle_hr(x64_, std::string("before ") + p.name)) << p.name;
            if (hr == 0) (void)vcall(got, 2);
        }
        pin_dir_ = 0;
        EXPECT_EQ(vcall(spt, 3, {static_cast<u64>(rendering), filter_obj(0)}), oracle_hr(x64_, "init"));
        EXPECT_EQ(vcall(spt, 3, {static_cast<u64>(rendering), filter_obj(0)}), oracle_hr(x64_, "init_again"));
        EXPECT_EQ(vcall(spt, 3, {static_cast<u64>(rendering), 0}), oracle_hr(x64_, "init_null_after"));
        GuestAddr seeking = 0;
        GuestAddr position = 0;
        for (const auto& p : probes) {
            const GuestAddr got = query(spt, *p.iid, &hr);
            EXPECT_EQ(hr, oracle_hr(x64_, std::string("after ") + p.name)) << p.name;
            if (p.iid == &kIidMediaSeeking) seeking = got;
            if (p.iid == &kIidMediaPosition) position = got;
            if (hr == 0 && p.iid != &kIidMediaSeeking && p.iid != &kIidMediaPosition) (void)vcall(got, 2);
        }
        ASSERT_NE(seeking, 0u);
        ASSERT_NE(position, 0u);
        // The pin is unconnected: every forwarded method is E_NOTIMPL and
        // its outputs are untouched (ms_duration=7 etc.).
        (void)memory_.write_u64(SCRATCH + 0x40, 7);
        EXPECT_EQ(vcall(seeking, 7, {SCRATCH + 0x40}), oracle_hr(x64_, "ms_getduration"));  // GetDuration
        EXPECT_EQ(memory_.read_u64(SCRATCH + 0x40).value(), 7u);
        (void)memory_.write_u32(SCRATCH + 0x40, 7);
        EXPECT_EQ(vcall(seeking, 3, {SCRATCH + 0x40}), oracle_hr(x64_, "ms_getcaps"));  // GetCapabilities
        EXPECT_EQ(memory_.read_u32(SCRATCH + 0x40).value(), 7u);
        EXPECT_EQ(vcall(position, 7, {SCRATCH + 0x40}), oracle_hr(x64_, "mp_getduration"));  // get_Duration
        (void)vcall(seeking, 2);
        (void)vcall(position, 2);
        EXPECT_EQ(vcall(spt, 2), 0u);  // release=0
    }
}

TEST_P(DShowVmr9Test, SeekingPassThruRefusesNullAndOutputPins) {
    GuestAddr spt = 0;
    ASSERT_EQ(create(kClsidSeekingPassThru, 0, kIidSeekingPassThru, spt), 0u);
    EXPECT_EQ(vcall(spt, 3, {0, 0}), oracle_hr(x64_, "init_null"));
    pin_dir_ = 1;  // PINDIR_OUTPUT
    EXPECT_EQ(vcall(spt, 3, {0, filter_obj(0)}), kEPointer);
    pin_dir_ = 0;
    EXPECT_EQ(vcall(spt, 3, {0, filter_obj(0)}), oracle_hr(x64_, "init_after_null"));
    EXPECT_EQ(vcall(spt, 2), 0u);
}

TEST_P(DShowVmr9Test, SeekingPassThruAggregatesThroughIUnknownOnly) {
    GuestAddr out = 0;
    EXPECT_EQ(create(kClsidSeekingPassThru, OUTER_OBJ, kIidSeekingPassThru, out),
              oracle_hr(x64_, "agg_non_iunknown"));
    EXPECT_EQ(out, 0u);  // null=1
    EXPECT_EQ(create(kClsidSeekingPassThru, OUTER_OBJ, kIidUnknown, out), oracle_hr(x64_, "agg_iunknown"));
    ASSERT_NE(out, 0u);
    outer_inner_ = out;
    u32 hr = 0;
    // The inner unknown's QI hands out the interface and AddRefs the outer.
    const long before = outer_refs_;
    const GuestAddr spt = query(out, kIidSeekingPassThru, &hr);
    EXPECT_EQ(hr, oracle_hr(x64_, "agg_qi_spt"));
    EXPECT_EQ(outer_refs_, before + 1);
    // Its IUnknown methods delegate to the outer.
    EXPECT_EQ(vcall(spt, 1), static_cast<u32>(before + 2));
    EXPECT_EQ(vcall(spt, 2), static_cast<u32>(before + 1));
    EXPECT_EQ(vcall(spt, 3, {0, filter_obj(0)}), oracle_hr(x64_, "agg_init"));
    EXPECT_EQ(vcall(spt, 3, {0, filter_obj(0)}), oracle_hr(x64_, "agg_init_again"));
    (void)vcall(spt, 2);
    EXPECT_EQ(vcall(out, 2), 0u);  // agg_release=0
}

TEST_P(DShowVmr9Test, Vmr9HasFourNamedInputPinsAndRenderingModeRules) {
    GuestAddr filter = 0;
    ASSERT_EQ(create(kClsidVmr9, 0, kIidBaseFilter, filter), 0u);
    ASSERT_NE(filter, 0u);

    // IBaseFilter::EnumPins (slot 10), IEnumPins::Next (slot 3),
    // IPin::QueryPinInfo (slot 8): PIN_INFO {IBaseFilter*, PIN_DIRECTION, WCHAR[128]}.
    const GuestAddr enum_out = SCRATCH + 0x100;
    ASSERT_EQ(vcall(filter, 10, {enum_out}), 0u);
    const GuestAddr pins = static_cast<GuestAddr>(ptr(enum_out));
    ASSERT_NE(pins, 0u);
    std::vector<std::u16string> names;
    for (;;) {
        const GuestAddr pin_out = SCRATCH + 0x110;
        wptr(pin_out, 0);
        if (vcall(pins, 3, {1, pin_out, 0}) != 0) break;
        const GuestAddr pin = static_cast<GuestAddr>(ptr(pin_out));
        const GuestAddr info = SCRATCH + 0x200;
        ASSERT_EQ(vcall(pin, 8, {info}), 0u);
        EXPECT_EQ(ptr(info), filter);
        EXPECT_EQ(memory_.read_u32(info + ps()).value(), 0u);  // PINDIR_INPUT
        names.push_back(wstr(info + ps() + 4));
        (void)vcall(static_cast<GuestAddr>(ptr(info)), 2);
        (void)vcall(pin, 2);
    }
    (void)vcall(pins, 2);
    ASSERT_EQ(names.size(), 4u);
    for (u32 i = 0; i < 4; ++i) {
        EXPECT_EQ(names[i], u"VMR Input" + std::u16string(1, static_cast<char16_t>(u'0' + i)));
    }

    u32 hr = 0;
    const GuestAddr config = query(filter, kIidFilterConfig9, &hr);
    ASSERT_EQ(hr, 0u);
    const GuestAddr value = SCRATCH + 0x300;
    // GetRenderingMode: windowed (VMR9Mode_Windowed = 1) by default.
    ASSERT_EQ(vcall(config, 9, {value}), 0u);
    EXPECT_EQ(memory_.read_u32(value).value(), 1u);
    EXPECT_EQ(vcall(config, 9, {0}), kEPointer);
    EXPECT_EQ(vcall(config, 8, {3}), kEInvalidArg);        // not a VMR9Mode
    EXPECT_EQ(vcall(config, 8, {4}), 0u);                  // VMR9Mode_Renderless
    ASSERT_EQ(vcall(config, 9, {value}), 0u);
    EXPECT_EQ(memory_.read_u32(value).value(), 4u);
    EXPECT_EQ(vcall(config, 8, {1}), 0u);                  // back to windowed: no effect
    ASSERT_EQ(vcall(config, 9, {value}), 0u);
    EXPECT_EQ(memory_.read_u32(value).value(), 4u);
    // GetNumberOfStreams reports the pins; SetNumberOfStreams enters mixing
    // mode once.
    ASSERT_EQ(vcall(config, 5, {value}), 0u);
    EXPECT_EQ(memory_.read_u32(value).value(), 4u);
    EXPECT_EQ(vcall(config, 4, {2}), 0u);
    ASSERT_EQ(vcall(config, 5, {value}), 0u);
    EXPECT_EQ(memory_.read_u32(value).value(), 2u);
    EXPECT_EQ(vcall(config, 4, {3}), kEFail);
    (void)vcall(config, 2);
    EXPECT_EQ(vcall(filter, 2), 0u);
}

TEST_P(DShowVmr9Test, Vmr9AggregatesThroughIUnknownOnly) {
    GuestAddr out = 0;
    EXPECT_EQ(create(kClsidVmr9, OUTER_OBJ, kIidBaseFilter, out), kENoInterface);
    EXPECT_EQ(out, 0u);
    ASSERT_EQ(create(kClsidVmr9, OUTER_OBJ, kIidUnknown, out), 0u);
    ASSERT_NE(out, 0u);
    outer_inner_ = out;
    u32 hr = 0;
    const long before = outer_refs_;
    const GuestAddr filter = query(out, kIidBaseFilter, &hr);
    EXPECT_EQ(hr, 0u);
    EXPECT_EQ(outer_refs_, before + 1);
    // The filter's IUnknown is the outer's.
    const GuestAddr identity = query(filter, kIidUnknown, &hr);
    EXPECT_EQ(hr, 0u);
    EXPECT_EQ(identity, OUTER_OBJ);
    (void)vcall(filter, 2);
    EXPECT_EQ(vcall(out, 2), 0u);
}

INSTANTIATE_TEST_SUITE_P(Bitness, DShowVmr9Test, ::testing::Values(false, true),
                         [](const ::testing::TestParamInfo<bool>& info) {
                             return info.param ? std::string("x64") : std::string("x86");
                         });
