// SPDX-License-Identifier: LGPL-2.1-only
//
// The video sample allocator (IMFVideoSampleAllocator(Ex),
// IMFVideoSampleAllocatorCallback, MFCreateVideoSampleAllocatorEx) in system
// memory and over a DXGI device manager, on both bitnesses, against
// FakeD3D11Bridge devices (whose CreateTexture2D is the guest-visible one).
//
// The replays rebuild the probe's rows in the probe's order (mf_dxgi_probe.c
// probe_allocator_system / _d3d11 / _callback, mf_m4_dxgi_probe.c
// probe_allocator_more / probe_allocator_notify_ex) and compare them line by
// line with the recordings.
#include "fake_d3d11_bridge.hpp"
#include "mf_oracle_replay.hpp"

#include "winapi/media/mfplat/mf_dxgi_exports.hpp"
#include "winapi/media/mfplat/mf_dxgi_manager.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/media_iids.hpp"

#include <cstdio>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mfdxgi;
using namespace vitreo::winapi::mfguid;

namespace {

constexpr MfGuid kSampleKey = mf_guid(0x7a1c0201, 0x3333, 0x4c4c, 0x9d, 0x9d, 1, 2, 3, 4, 5, 6);
constexpr MfGuid MFMediaType_Video = mf_guid(0x73646976, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
inline MfGuid fourcc_subtype(u32 fcc) { return mf_guid(fcc, 0, 0x10, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71); }
constexpr u32 kNv12 = 0x3231564E, kP010 = 0x30313050, kYv12 = 0x32315659, kRgb32 = 22;

u32 slot_of(MfIface iface, const char* name) {
    for (u32 s = 0; s < MfObjectTable::slot_count(iface); ++s)
        if (std::string(MfObjectTable::slot_method_name(iface, s)) == name) return s;
    ADD_FAILURE() << name;
    return 0;
}

class MfSampleAllocatorTest : public MfPlatformFixture {
protected:
    using LONG = i32;
    void SetUp() override {
        MfPlatformFixture::SetUp();
        mgr.runtime().staged_contracts = true;
        bridge = std::make_shared<FakeD3D11Bridge>(*this);
        mgr.services().d3d11 = bridge;
        dx = create_mfplat_dxgi_exports(mgr);
        for (usize i = 0; i < dx.entries.size(); ++i) dx_index[dx.entries[i].name] = i;
    }
    void TearDown() override {
        mgr.dxgi().shutdown(marshaler);
        MfPlatformFixture::TearDown();
    }
    u32 call_dx(const std::string& name, const std::vector<u64>& args) {
        auto it = dx_index.find(name);
        EXPECT_NE(it, dx_index.end()) << name;
        if (it == dx_index.end()) return 0xDEADBEEF;
        place_args_on(cpu, args);
        dx.entries[it->second].handler(marshaler);
        return static_cast<u32>(cpu.gpr.rax);
    }
    GuestAddr create_allocator() {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(call_dx("MFCreateVideoSampleAllocatorEx", {put_guid(kIidIMFVideoSampleAllocatorEx), out}), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    GuestAddr create_manager_with(GuestAddr device) {
        const GuestAddr t = alloc(4), out = out_ptr();
        EXPECT_EQ(call_dx("MFCreateDXGIDeviceManager", {t, out}), S_OK_HR);
        const GuestAddr mc = static_cast<GuestAddr>(rd_ptr(out));
        EXPECT_EQ(hr(MfIface::DxgiDeviceManager, mc, 7, {device, rd32(t)}), S_OK_HR);
        return mc;
    }
    /// A Vitreo media type (MFCreateMediaType), the probe's nv12_type.
    GuestAddr video_type(u32 fcc, u32 w, u32 h, bool partial = false) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::MediaType, out), S_OK_HR);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
        auto obj = mgr.table().find_as<MfAttributeObject>(t);
        obj->attrs.set_guid(marshaler, MF_MT_MAJOR_TYPE, MFMediaType_Video);
        obj->attrs.set_guid(marshaler, MF_MT_SUBTYPE, fourcc_subtype(fcc));
        if (!partial) {
            obj->attrs.set_u64(marshaler, MF_MT_FRAME_SIZE, (u64{w} << 32) | h);
            obj->attrs.set_u64(marshaler, MF_MT_FRAME_RATE, (u64{30} << 32) | 1);
            obj->attrs.set_u64(marshaler, MF_MT_PIXEL_ASPECT_RATIO, (u64{1} << 32) | 1);
            obj->attrs.set_u32(marshaler, MF_MT_INTERLACE_MODE, 2);
        }
        return t;
    }
    GuestAddr attributes(std::initializer_list<std::pair<MfGuid, u32>> u32s) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::Attributes, out), S_OK_HR);
        const GuestAddr a = static_cast<GuestAddr>(rd_ptr(out));
        auto obj = mgr.table().find_as<MfAttributeObject>(a);
        for (const auto& [k, v] : u32s) obj->attrs.set_u32(marshaler, k, v);
        return a;
    }
    u32 a(GuestAddr alloc_cell, u32 slot, std::vector<u64> args = {}) {
        return hr(MfIface::VideoSampleAllocatorEx, alloc_cell, slot, std::move(args));
    }
    // Slots: SetDirectXManager 3, Uninitialize 4, Initialize 5, AllocateSample 6, InitializeEx 7.
    u32 allocate(GuestAddr ac, GuestAddr& s) {
        const GuestAddr out = out_ptr();
        const u32 r = a(ac, 6, {out});
        s = r == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(out)) : 0;
        return r;
    }
    void release_sample(GuestAddr& s) {
        if (s) (void)release(MfIface::Sample, s);
        s = 0;
    }
    /// The probe's sample_rows: "name: buffers=N max=M 2d=X dxgi=Y [sub=S] tracked=T"; the first
    /// buffer's texture (one reference) to @p tex when asked.
    void sample_rows(const std::string& name, GuestAddr s, GuestAddr* tex = nullptr) {
        const GuestAddr n = alloc(4);
        (void)hr(MfIface::Sample, s, slot_of(MfIface::Sample, "GetBufferCount"), {n});
        std::string line = name + ": buffers=" + std::to_string(rd32(n));
        const GuestAddr bo = out_ptr();
        if (hr(MfIface::Sample, s, slot_of(MfIface::Sample, "GetBufferByIndex"), {0, bo}) == S_OK_HR) {
            const GuestAddr b = static_cast<GuestAddr>(rd_ptr(bo));
            const GuestAddr mx = alloc(4);
            (void)hr(MfIface::MediaBuffer, b, 7, {mx});
            auto [h2, p2] = qi(MfIface::MediaBuffer, b, kIidIMF2DBuffer);
            line += " max=" + std::to_string(rd32(mx)) + " 2d=" + (h2 == S_OK_HR ? "1" : "0");
            if (p2) (void)release(MfIface::Buffer2D2, p2);
            auto [hd, pd] = qi(MfIface::MediaBuffer, b, kIidIMFDXGIBuffer);
            if (hd == S_OK_HR) {
                const GuestAddr sub = alloc(4), to = out_ptr();
                (void)hr(MfIface::DxgiBuffer, pd, 4, {sub});
                (void)hr(MfIface::DxgiBuffer, pd, 3, {put_guid(kIidID3D11Texture2D), to});
                line += " dxgi=1 sub=" + std::to_string(rd32(sub));
                const GuestAddr t = static_cast<GuestAddr>(rd_ptr(to));
                if (tex) *tex = t;
                else if (t) --fake(t).refs;
                (void)release(MfIface::DxgiBuffer, pd);
            } else {
                line += " dxgi=0";
            }
            (void)release(MfIface::MediaBuffer, b);
        }
        auto [ht, pt] = qi(MfIface::Sample, s, kIidIMFTrackedSample);
        line += std::string(" tracked=") + (ht == S_OK_HR ? "1" : "0");
        if (pt) (void)release(MfIface::TrackedSample, pt);
        rows.push_back(line);
    }
    static const char* format_name(u32 f) {
        switch (f) {
            case 103: return "DXGI_FORMAT_NV12";
            case 104: return "DXGI_FORMAT_P010";
            case 87: return "DXGI_FORMAT_B8G8R8A8_UNORM";
            case 88: return "DXGI_FORMAT_B8G8R8X8_UNORM";
            default: return "?";
        }
    }
    static std::string flags(u32 v, std::initializer_list<std::pair<u32, const char*>> names) {
        if (v == 0) return "0";
        std::string out;
        for (const auto& [bit, n] : names)
            if (v & bit) out += (out.empty() ? "" : "|") + std::string(n), v &= ~bit;
        if (v) {
            char b[16];
            std::snprintf(b, sizeof b, "0x%x", v);
            out += (out.empty() ? "" : "|") + std::string(b);
        }
        return out;
    }
    void tex_desc_row(const std::string& name, GuestAddr t) {
        const MfTextureDesc d = bridge->texture(t).desc;
        const char* usage = d.usage == 0 ? "D3D11_USAGE_DEFAULT" : d.usage == 3 ? "D3D11_USAGE_STAGING" : "?";
        rows.push_back(name + ": " + std::to_string(d.width) + "x" + std::to_string(d.height) + " fmt=" + format_name(d.format) +
                       " array=" + std::to_string(d.array_size) + " mips=" + std::to_string(d.mip_levels) + " usage=" + usage +
                       " bind=" + flags(d.bind_flags, {{0x8, "D3D11_BIND_SHADER_RESOURCE"}, {0x20, "D3D11_BIND_RENDER_TARGET"},
                                                       {0x200, "D3D11_BIND_DECODER"}}) +
                       " misc=" + flags(d.misc_flags, {{0x2, "D3D11_RESOURCE_MISC_SHARED"},
                                                       {0x100, "D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX"}}) +
                       " cpu=" + std::to_string(d.cpu_access_flags));
    }
    // A guest IMFVideoSampleAllocatorNotify(Ex): counts and threads.
    struct Notify {
        GuestAddr cell{0};
        std::shared_ptr<std::atomic<int>> released = std::make_shared<std::atomic<int>>(0);
        std::shared_ptr<std::atomic<int>> pruned = std::make_shared<std::atomic<int>>(0);
        std::shared_ptr<std::atomic<int>> other = std::make_shared<std::atomic<int>>(0);
    };
    Notify make_notify() {
        Notify n;
        n.cell = make_fake({kIidIMFVideoSampleAllocatorNotify, kIidIMFVideoSampleAllocatorNotifyEx});
        const auto owner = std::this_thread::get_id();
        auto rel = n.released, pr = n.pruned, ot = n.other;
        fake(n.cell).slots[3] = [rel, ot, owner](Marshaler&, const u64*, usize) {
            ++*rel;
            if (std::this_thread::get_id() != owner) ++*ot;
            return S_OK_HR;
        };
        fake(n.cell).slots[4] = [pr](Marshaler&, const u64*, usize) {
            ++*pr;
            return S_OK_HR;
        };
        return n;
    }
    /// The probe's settle: free count and notify counts stable for 200 ms (2 s cap).
    LONG settle(GuestAddr cb, const Notify& n) {
        i64 last_free = -2, last_rel = -2, last_pr = -2, fc = -1;
        const auto start = std::chrono::steady_clock::now();
        auto stable = start;
        while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(2000) &&
               std::chrono::steady_clock::now() - stable < std::chrono::milliseconds(200)) {
            const GuestAddr o = alloc(4);
            (void)hr(MfIface::VideoSampleAllocatorCallback, cb, 4, {o});
            fc = static_cast<i32>(rd32(o));
            if (fc != last_free || *n.released != last_rel || *n.pruned != last_pr) {
                last_free = fc;
                last_rel = *n.released;
                last_pr = *n.pruned;
                stable = std::chrono::steady_clock::now();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return static_cast<LONG>(fc);
    }
    static std::string hex8(u32 v) {
        char b[16];
        std::snprintf(b, sizeof b, "%08x", v);
        return b;
    }
    void row(const std::string& n, u32 h) { rows.push_back(n + " -> " + hex8(h)); }
    void rowv(const std::string& n, u32 h, u64 v) { rows.push_back(n + " -> " + hex8(h) + " " + std::to_string(v)); }
    static std::string same(GuestAddr x, GuestAddr y) { return x == y ? "same" : "other"; }
    void qi_row(const std::string& prefix, GuestAddr cell, const MfGuid& iid, const char* name) {
        auto [h, p] = qi(MfIface::VideoSampleAllocatorEx, cell, iid);
        row(prefix + " QI " + name, h);
        if (h == S_OK_HR && p) (void)mgr.table().release(marshaler, p);  // whichever interface it is
    }

    std::vector<std::string> run_system();
    std::vector<std::string> run_d3d11();
    std::vector<std::string> run_callback();
    std::vector<std::string> run_m4();

    std::shared_ptr<FakeD3D11Bridge> bridge;
    DllExports dx;
    std::map<std::string, usize> dx_index;
    std::vector<std::string> rows;
};

INSTANTIATE_TEST_SUITE_P(Bitness, MfSampleAllocatorTest, ::testing::Values(true, false), bits_name);

std::vector<std::string> MfSampleAllocatorTest::run_system() {
    rows.clear();
    const GuestAddr t = video_type(kNv12, 176, 144);
    const GuestAddr ac = create_allocator();
    row("MFCreateVideoSampleAllocatorEx", S_OK_HR);
    qi_row("allocator", ac, kIidIMFVideoSampleAllocator, "IID_IMFVideoSampleAllocator");
    qi_row("allocator", ac, kIidIMFVideoSampleAllocatorCallback, "IID_IMFVideoSampleAllocatorCallback");
    qi_row("allocator", ac, kIidIMFGetService, "IID_IMFGetService");
    GuestAddr s[6] = {};
    row("AllocateSample before init", allocate(ac, s[0]));
    release_sample(s[0]);
    row("InitializeSampleAllocatorEx(4, 2) initial exceeds max", a(ac, 7, {4, 2, 0, t}));
    row("InitializeSampleAllocatorEx(0, 0)", a(ac, 7, {0, 0, 0, t}));
    (void)a(ac, 4);
    row("InitializeSampleAllocator(4, NULL type)", a(ac, 5, {4, 0}));
    {
        const GuestAddr pt = video_type(kNv12, 0, 0, true);
        row("InitializeSampleAllocator(4, partial type)", a(ac, 5, {4, pt}));
        (void)a(ac, 4);
    }
    row("InitializeSampleAllocator(0, NV12 176x144)", a(ac, 5, {0, t}));
    (void)a(ac, 4);
    row("InitializeSampleAllocator(4, NV12 176x144)", a(ac, 5, {4, t}));
    row("InitializeSampleAllocator again while initialised", a(ac, 5, {4, t}));
    for (int i = 0; i < 5; ++i) {
        const u32 h = allocate(ac, s[i]);
        row("AllocateSample #" + std::to_string(i + 1), h);
        if (h == S_OK_HR && i == 0) sample_rows("system sample", s[i]);
    }
    {
        (void)hr(MfIface::Sample, s[0], slot_of(MfIface::Sample, "SetUINT32"), {put_guid(kSampleKey), 7});
        std::vector<u64> args = {999};
        if (!is64) args = {999, 0};
        (void)hr(MfIface::Sample, s[0], slot_of(MfIface::Sample, "SetSampleTime"), args);
        release_sample(s[0]);
        // The probe asks at once; Windows recycles on a work queue before the
        // pool runs dry: wait for the sample to be back.
        u32 h = 0;
        EXPECT_TRUE(eventually([&] {
            h = allocate(ac, s[0]);
            return h == S_OK_HR;
        }));
        row("AllocateSample after one release", h);
        if (s[0]) {
            const GuestAddr v = alloc(4), tm = alloc(8);
            const u32 ha = hr(MfIface::Sample, s[0], slot_of(MfIface::Sample, "GetUINT32"), {put_guid(kSampleKey), v});
            const u32 ht = hr(MfIface::Sample, s[0], slot_of(MfIface::Sample, "GetSampleTime"), {tm});
            rows.push_back("recycled sample: probe key " + hex8(ha) + " time " + hex8(ht));
        }
    }
    row("UninitializeSampleAllocator with outstanding samples", a(ac, 4));
    for (auto& x : s) release_sample(x);
    row("AllocateSample after uninit", allocate(ac, s[0]));
    release_sample(s[0]);
    {
        const GuestAddr t2 = video_type(kNv12, 320, 240);
        row("InitializeSampleAllocator(2, NV12 320x240) re-init", a(ac, 5, {2, t2}));
        const u32 h = allocate(ac, s[0]);
        row("AllocateSample after re-init", h);
        if (s[0]) sample_rows("re-init sample", s[0]);
        release_sample(s[0]);
    }
    {
        const GuestAddr at = attributes({{MF_SA_BUFFERS_PER_SAMPLE, 2}});
        (void)a(ac, 4);
        row("InitializeSampleAllocatorEx(1, 2, BUFFERS_PER_SAMPLE=2) system", a(ac, 7, {1, 2, at, t}));
        const u32 h = allocate(ac, s[0]);
        row("AllocateSample BUFFERS_PER_SAMPLE=2 system", h);
        if (s[0]) sample_rows("buffers-per-sample-2 system sample", s[0]);
        release_sample(s[0]);
    }
    (void)a(ac, 4);
    // Recorded "allocator final Release -> 1": the sample released just
    // before is still on its way back to the allocator, which it keeps
    // alive; the count is 0 once it has arrived (a race on Windows too).
    // Every outstanding return holds the allocator, so the count could be
    // 1 + returns in flight (5 released after the uninit above); wait until
    // only the test's reference is left so the row is 0 deterministically.
    EXPECT_TRUE(eventually([&] {
        (void)add_ref(MfIface::VideoSampleAllocatorEx, ac);
        return release(MfIface::VideoSampleAllocatorEx, ac) == 1;
    }));
    const u32 left = release(MfIface::VideoSampleAllocatorEx, ac);
    rowv("allocator final Release", S_OK_HR, left);
    return rows;
}

TEST_P(MfSampleAllocatorTest, ReplaysTheM0SystemSection) {
    const Recording r = Recording::load("mf_dxgi_probe", is64 ? 64 : 32);
    const auto want = r.section("IMFVideoSampleAllocatorEx system");
    const auto got = run_system();
    ASSERT_EQ(got.size(), want.size());
    for (usize i = 0; i < got.size(); ++i) {
        if (want[i] == "allocator final Release -> 00000000 1" && got[i] == "allocator final Release -> 00000000 0")
            continue;  // the race above: the sample already came back
        EXPECT_EQ(got[i], want[i]) << "row " << i;
    }
}

std::vector<std::string> MfSampleAllocatorTest::run_d3d11() {
    rows.clear();
    const GuestAddr dev = bridge->make_device(2);
    const GuestAddr mc = create_manager_with(dev);
    const GuestAddr t = video_type(kNv12, 176, 144);
    struct Cfg { const char* name; std::vector<std::pair<MfGuid, u32>> a; };
    const Cfg cfgs[] = {
        {"defaults", {}},
        {"BINDFLAGS=DECODER", {{MF_SA_D3D11_BINDFLAGS, 0x200}}},
        {"BINDFLAGS=SHADER_RESOURCE|RENDER_TARGET", {{MF_SA_D3D11_BINDFLAGS, 0x28}}},
        {"USAGE=DEFAULT", {{MF_SA_D3D11_USAGE, 0}}},
        {"USAGE=STAGING", {{MF_SA_D3D11_USAGE, 3}}},
        {"SHARED", {{MF_SA_D3D11_SHARED, 1}}},
        {"SHARED_WITHOUT_MUTEX", {{MF_SA_D3D11_SHARED_WITHOUT_MUTEX, 1}}},
        {"BUFFERS_PER_SAMPLE=1", {{MF_SA_BUFFERS_PER_SAMPLE, 1}}},
        {"BUFFERS_PER_SAMPLE=2", {{MF_SA_BUFFERS_PER_SAMPLE, 2}}},
    };
    for (usize c = 0; c < std::size(cfgs); ++c) {
        const std::string n = std::string("[") + cfgs[c].name + "]";
        const GuestAddr ac = create_allocator();
        row(n + " SetDirectXManager", a(ac, 3, {mc}));
        const GuestAddr at = attributes({});
        for (const auto& [k, v] : cfgs[c].a) mgr.table().find_as<MfAttributeObject>(at)->attrs.set_u32(marshaler, k, v);
        const u32 h = a(ac, 7, {2, 3, at, t});
        row(n + " InitializeSampleAllocatorEx(2, 3)", h);
        GuestAddr s[3] = {}, tex[3] = {};
        if (h == S_OK_HR) {
            for (int i = 0; i < 3; ++i) {
                const u32 r = allocate(ac, s[i]);
                if (r != S_OK_HR) {
                    row(n + " AllocateSample #" + std::to_string(i + 1), r);
                    continue;
                }
                sample_rows(n + " sample " + std::to_string(i + 1), s[i], &tex[i]);
                if (tex[i] && i == 0) tex_desc_row(n + " texture", tex[i]);
            }
            rows.push_back(n + " distinct_textures: " +
                           ((tex[0] && tex[1] && tex[2] && tex[0] != tex[1] && tex[1] != tex[2] && tex[0] != tex[2]) ? "1" : "0"));
            GuestAddr extra = 0;
            row(n + " AllocateSample beyond max", allocate(ac, extra));
            release_sample(extra);
            if (c == 0) row("SetDirectXManager(NULL) after init", a(ac, 3, {0}));
        }
        for (int i = 0; i < 3; ++i) {
            if (tex[i]) --fake(tex[i]).refs;
            release_sample(s[i]);
        }
        (void)a(ac, 4);
        (void)release(MfIface::VideoSampleAllocatorEx, ac);
    }
    {
        const GuestAddr ac = create_allocator();
        const GuestAddr notmgr = attributes({});
        row("SetDirectXManager(non-manager IUnknown)", a(ac, 3, {notmgr}));
        row("SetDirectXManager(device itself)", a(ac, 3, {dev}));
        row("InitializeSampleAllocator after device-as-manager", a(ac, 5, {2, t}));
        (void)a(ac, 4);
        (void)release(MfIface::VideoSampleAllocatorEx, ac);
    }
    (void)release(MfIface::DxgiDeviceManager, mc);
    return rows;
}

TEST_P(MfSampleAllocatorTest, ReplaysTheM0D3D11Section) {
    const Recording r = Recording::load("mf_dxgi_probe", is64 ? 64 : 32);
    const auto want = r.section("IMFVideoSampleAllocatorEx d3d11");
    const auto got = run_d3d11();
    ASSERT_EQ(got.size(), want.size());
    for (usize i = 0; i < got.size(); ++i) EXPECT_EQ(got[i], want[i]) << "row " << i;
}

std::vector<std::string> MfSampleAllocatorTest::run_callback() {
    rows.clear();
    const GuestAddr t = video_type(kNv12, 176, 144);
    const GuestAddr ac = create_allocator();
    auto [qh, cb] = qi(MfIface::VideoSampleAllocatorEx, ac, kIidIMFVideoSampleAllocatorCallback);
    row("QI IMFVideoSampleAllocatorCallback", qh);
    Notify n = make_notify();
    const GuestAddr fc = alloc(4);
    fill(fc, 4, 0xFF);
    const auto cbh = [&](u32 slot, std::vector<u64> args) { return hr(MfIface::VideoSampleAllocatorCallback, cb, slot, args); };
    rowv("GetFreeSampleCount before init", cbh(4, {fc}), rd32(fc));
    (void)a(ac, 7, {2, 3, 0, t});
    rowv("GetFreeSampleCount after init(2, 3)", cbh(4, {fc}), rd32(fc));
    row("SetCallback(notify)", cbh(3, {n.cell}));
    rowv("notify refcount held", S_OK_HR, fake(n.cell).refs);
    GuestAddr s[3] = {};
    for (int i = 0; i < 3; ++i) {
        (void)allocate(ac, s[i]);
        (void)cbh(4, {fc});
        rowv("GetFreeSampleCount after allocate " + std::to_string(i + 1), S_OK_HR, rd32(fc));
    }
    for (int i = 0; i < 2; ++i) {
        release_sample(s[i]);
        const LONG free_now = settle(cb, n);
        rows.push_back("after release " + std::to_string(i + 1) + ": free=" + std::to_string(free_now) +
                       " notify_release=" + std::to_string(n.released->load()) + " thread=" +
                       (n.released->load() ? (n.other->load() ? "different" : "same") : "none"));
    }
    row("UninitializeSampleAllocator with 1 outstanding", a(ac, 4));
    rows.push_back("after uninit: notify_release=" + std::to_string(n.released->load()) +
                   " prune=" + std::to_string(n.pruned->load()));
    release_sample(s[2]);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    rows.push_back("after last release: notify_release=" + std::to_string(n.released->load()) +
                   " prune=" + std::to_string(n.pruned->load()));
    row("SetCallback(NULL)", cbh(3, {0}));
    rowv("notify refcount after SetCallback(NULL)", S_OK_HR, fake(n.cell).refs);
    (void)release(MfIface::VideoSampleAllocatorCallback, cb);
    (void)release(MfIface::VideoSampleAllocatorEx, ac);
    return rows;
}

TEST_P(MfSampleAllocatorTest, ReplaysTheM0CallbackSection) {
    const Recording r = Recording::load("mf_dxgi_probe", is64 ? 64 : 32);
    const auto want = r.section("IMFVideoSampleAllocatorCallback");
    const auto got = run_callback();
    ASSERT_EQ(got.size(), want.size());
    for (usize i = 0; i < got.size(); ++i) EXPECT_EQ(got[i], want[i]) << "row " << i;
}

std::vector<std::string> MfSampleAllocatorTest::run_m4() {
    rows.clear();
    rows.push_back("== Allocator more");
    const GuestAddr dev = bridge->make_device(2);
    const GuestAddr mc = create_manager_with(dev);
    const auto one = [&](const std::string& name, GuestAddr type, GuestAddr at) {
        const GuestAddr ac = create_allocator();
        (void)a(ac, 3, {mc});
        const u32 h = a(ac, 7, {1, 1, at, type});
        row("[" + name + "] InitializeSampleAllocatorEx", h);
        if (h == S_OK_HR) {
            GuestAddr s = 0, tex = 0;
            const u32 r = allocate(ac, s);
            if (r != S_OK_HR) row("[" + name + "] AllocateSample", r);
            else {
                sample_rows("[" + name + "] sample", s, &tex);
                if (tex) tex_desc_row("[" + name + "] texture", tex);
                if (tex) --fake(tex).refs;
            }
            release_sample(s);
        }
        (void)a(ac, 4);
        (void)release(MfIface::VideoSampleAllocatorEx, ac);
    };
    one("NV12 1920x1080", video_type(kNv12, 1920, 1080), 0);
    one("P010 176x144", video_type(kP010, 176, 144), 0);
    one("RGB32 64x64", video_type(kRgb32, 64, 64), 0);
    one("YV12 176x144", video_type(kYv12, 176, 144), 0);
    const GuestAddr t = video_type(kNv12, 176, 144);
    const std::pair<const char*, std::pair<MfGuid, u32>> cases[] = {
        {"ALLOW_DYNAMIC_YUV_TEXTURE=1", {MF_SA_D3D11_ALLOW_DYNAMIC_YUV_TEXTURE, 1}},
        {"HW_PROTECTED=1", {MF_SA_D3D11_HW_PROTECTED, 1}},
        {"ALLOCATE_DISPLAYABLE_RESOURCES=1", {MF_SA_D3D11_ALLOCATE_DISPLAYABLE_RESOURCES, 1}},
        {"BINDFLAGS=SHADER_RESOURCE", {MF_SA_D3D11_BINDFLAGS, 0x8}},
        {"BINDFLAGS=DECODER|SHADER_RESOURCE", {MF_SA_D3D11_BINDFLAGS, 0x208}},
        {"USAGE=DYNAMIC", {MF_SA_D3D11_USAGE, 2}},
        {"USAGE=IMMUTABLE", {MF_SA_D3D11_USAGE, 1}},
        {"SHARED=0", {MF_SA_D3D11_SHARED, 0}},
        {"AWARE=1", {MF_SA_D3D11_AWARE, 1}},
    };
    for (const auto& [n, kv] : cases) one(n, t, attributes({kv}));
    {
        const GuestAddr at = attributes({});
        MfAttributeStore::Item it;
        it.key = MF_SA_D3D11_BINDFLAGS;
        it.vt = kVtLpwstr;
        it.str = u"8";
        mgr.table().find_as<MfAttributeObject>(at)->attrs.set(marshaler, it);
        one("BINDFLAGS as string", t, at);
    }
    one("SHARED and SHARED_WITHOUT_MUTEX", t, attributes({{MF_SA_D3D11_SHARED, 1}, {MF_SA_D3D11_SHARED_WITHOUT_MUTEX, 1}}));
    {
        const GuestAddr ac = create_allocator();
        (void)a(ac, 3, {mc});
        (void)a(ac, 7, {1, 1, attributes({{MF_SA_BUFFERS_PER_SAMPLE, 2}}), t});
        GuestAddr s = 0;
        row("[bps2] AllocateSample", allocate(ac, s));
        GuestAddr t0 = 0, t1 = 0;
        {
            const GuestAddr bo = out_ptr();
            for (u32 i = 0; i < 2; ++i) {
                (void)hr(MfIface::Sample, s, slot_of(MfIface::Sample, "GetBufferByIndex"), {i, bo});
                const GuestAddr b = static_cast<GuestAddr>(rd_ptr(bo));
                auto [hd, pd] = qi(MfIface::MediaBuffer, b, kIidIMFDXGIBuffer);
                const GuestAddr to = out_ptr();
                (void)hr(MfIface::DxgiBuffer, pd, 3, {put_guid(kIidID3D11Texture2D), to});
                (i == 0 ? t0 : t1) = static_cast<GuestAddr>(rd_ptr(to));
                (void)release(MfIface::DxgiBuffer, pd);
                (void)release(MfIface::MediaBuffer, b);
            }
        }
        rows.push_back(std::string("[bps2] buffer textures: ") + (t0 && t1 ? (t0 == t1 ? "same" : "distinct") : "missing"));
        --fake(t1).refs;
        const GuestAddr keep = s;
        (void)add_ref(MfIface::Sample, keep);
        release_sample(s);
        GuestAddr s2 = 0;
        row("[bps2] AllocateSample while the only sample is still referenced", allocate(ac, s2));
        release_sample(s2);
        (void)release(MfIface::Sample, keep);
        u32 h = 0;
        EXPECT_TRUE(eventually([&] {
            h = allocate(ac, s2);
            return h == S_OK_HR;
        }));
        row("[bps2] AllocateSample after release", h);
        if (s2) {
            rows.push_back("[bps2] recycled sample identity -> 00000000 " + same(s2, keep));
            const GuestAddr bo = out_ptr();
            (void)hr(MfIface::Sample, s2, slot_of(MfIface::Sample, "GetBufferByIndex"), {0, bo});
            const GuestAddr b = static_cast<GuestAddr>(rd_ptr(bo));
            auto [hd, pd] = qi(MfIface::MediaBuffer, b, kIidIMFDXGIBuffer);
            const GuestAddr to = out_ptr();
            (void)hr(MfIface::DxgiBuffer, pd, 3, {put_guid(kIidID3D11Texture2D), to});
            const GuestAddr tr = static_cast<GuestAddr>(rd_ptr(to));
            rows.push_back("[bps2] recycled texture identity -> 00000000 " + same(tr, t0));
            --fake(tr).refs;
            (void)release(MfIface::DxgiBuffer, pd);
            (void)release(MfIface::MediaBuffer, b);
        }
        release_sample(s2);
        --fake(t0).refs;
        (void)a(ac, 4);
        (void)release(MfIface::VideoSampleAllocatorEx, ac);
    }
    {
        // The probe settles 500 ms here; nothing of ours is asynchronous at this point
        // except returning samples.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const GuestAddr ac = create_allocator();
        const auto refs = [&] { return mgr.table().find(mc)->object->refs.load(); };
        const u32 b0 = refs();
        (void)a(ac, 3, {mc});
        rows.push_back("manager refcount before=" + std::to_string(b0) + " after SetDirectXManager=" + std::to_string(refs()));
        (void)a(ac, 7, {1, 2, 0, t});
        rows.push_back("manager refcount after init=" + std::to_string(refs()));
        GuestAddr s = 0, s2 = 0;
        (void)allocate(ac, s);
        row("SetDirectXManager(NULL) with an outstanding sample", a(ac, 3, {0}));
        rows.push_back("manager refcount after SetDirectXManager(NULL)=" + std::to_string(refs()));
        const u32 h = allocate(ac, s2);
        row("AllocateSample after SetDirectXManager(NULL)", h);
        if (s2) sample_rows("sample after SetDirectXManager(NULL)", s2);
        release_sample(s2);
        release_sample(s);
        (void)a(ac, 4);
        row("InitializeSampleAllocatorEx(0, 0) after SetDirectXManager(NULL)", a(ac, 7, {0, 0, 0, t}));
        (void)a(ac, 4);
        (void)a(ac, 3, {mc});
        row("d3d InitializeSampleAllocatorEx(0, 0)", a(ac, 7, {0, 0, 0, t}));
        row("d3d AllocateSample after (0, 0)", allocate(ac, s));
        release_sample(s);
        (void)a(ac, 4);
        row("d3d InitializeSampleAllocatorEx(1, 1, NULL type)", a(ac, 7, {1, 1, 0, 0}));
        (void)a(ac, 7, {1, 1, 0, t});
        row("AllocateSample(NULL)", a(ac, 6, {0}));
        (void)a(ac, 4);
        EXPECT_TRUE(eventually([&] { return mgr.table().find(ac)->object->refs.load() == 1u; }));  // samples back
        rows.push_back("manager refcount before allocator release=" + std::to_string(refs()));
        (void)release(MfIface::VideoSampleAllocatorEx, ac);
        rows.push_back("manager refcount after allocator release=" + std::to_string(refs()));
    }
    rows.push_back("== Allocator notify ex");
    {
        const GuestAddr ac = create_allocator();
        auto [qh, cb] = qi(MfIface::VideoSampleAllocatorEx, ac, kIidIMFVideoSampleAllocatorCallback);
        Notify n = make_notify();
        const auto cbh = [&](u32 slot, std::vector<u64> args) { return hr(MfIface::VideoSampleAllocatorCallback, cb, slot, args); };
        row("InitializeSampleAllocatorEx(1, 3)", a(ac, 7, {1, 3, 0, t}));
        row("SetCallback(notify ex)", cbh(3, {n.cell}));
        GuestAddr s[3] = {};
        for (auto& x : s) (void)allocate(ac, x);
        const GuestAddr fc = alloc(4);
        (void)cbh(4, {fc});
        rows.push_back("after 3 allocations (initial 1): free=" + std::to_string(static_cast<i32>(rd32(fc))));
        release_sample(s[0]);
        LONG f = settle(cb, n);
        rows.push_back("after release 1: free=" + std::to_string(f) + " notify_release=" + std::to_string(n.released->load()) +
                       " prune=" + std::to_string(n.pruned->load()) + " thread=" +
                       (n.released->load() ? (n.other->load() ? "different" : "same") : "none"));
        release_sample(s[1]);
        f = settle(cb, n);
        rows.push_back("after release 2: free=" + std::to_string(f) + " notify_release=" + std::to_string(n.released->load()) +
                       " prune=" + std::to_string(n.pruned->load()));
        row("UninitializeSampleAllocator with 1 outstanding", a(ac, 4));
        rows.push_back("after uninit: notify_release=" + std::to_string(n.released->load()) +
                       " prune=" + std::to_string(n.pruned->load()));
        fill(fc, 4, 0xFF);
        rowv("GetFreeSampleCount after uninit", cbh(4, {fc}), rd32(fc));
        release_sample(s[2]);
        (void)settle(cb, n);
        rows.push_back("after last release: notify_release=" + std::to_string(n.released->load()) +
                       " prune=" + std::to_string(n.pruned->load()));
        row("re-init InitializeSampleAllocatorEx(1, 2)", a(ac, 7, {1, 2, 0, t}));
        (void)allocate(ac, s[0]);
        release_sample(s[0]);
        (void)settle(cb, n);
        rows.push_back("after re-init release: notify_release=" + std::to_string(n.released->load()) +
                       " prune=" + std::to_string(n.pruned->load()));
        rowv("notify refcount held", S_OK_HR, fake(n.cell).refs);
        (void)a(ac, 4);
        (void)release(MfIface::VideoSampleAllocatorCallback, cb);
        rowv("allocator final Release", S_OK_HR, release(MfIface::VideoSampleAllocatorEx, ac));
        rowv("notify refcount after allocator release", S_OK_HR, fake(n.cell).refs);
    }
    (void)release(MfIface::DxgiDeviceManager, mc);
    return rows;
}

TEST_P(MfSampleAllocatorTest, ReplaysTheM4AllocatorSections) {
    const Recording r = Recording::load("mf_m4_dxgi_probe", is64 ? 64 : 32);
    std::vector<std::string> want;
    for (const char* s : {"Allocator more", "Allocator notify ex"}) {
        want.push_back(std::string("== ") + s);
        for (const auto& l : r.section(s)) want.push_back(l);
    }
    const auto got = run_m4();
    ASSERT_EQ(got.size(), want.size());
    for (usize i = 0; i < got.size(); ++i) EXPECT_EQ(got[i], want[i]) << "row " << i;
}

TEST_P(MfSampleAllocatorTest, D3DAllocationLocksTheDevice) {
    // A guest-implemented manager logs its calls: each texture creation is
    // between OpenDeviceHandle / LockDevice(TRUE) and UnlockDevice / CloseDeviceHandle.
    const GuestAddr dev = bridge->make_device(1);
    const GuestAddr gm = make_fake({kIidIMFDXGIDeviceManager});
    auto log = std::make_shared<std::vector<std::string>>();
    auto& f = fake(gm);
    f.slots[6] = [this, log](Marshaler& m, const u64* a2, usize) {
        log->push_back("open");
        (void)m.write_ptr(static_cast<GuestAddr>(a2[1]), 0x44);
        return S_OK_HR;
    };
    f.slots[5] = [this, log, dev](Marshaler& m, const u64* a2, usize) {
        log->push_back(std::string("lock block=") + (static_cast<u32>(a2[4]) ? "1" : "0"));
        (void)m.write_ptr(static_cast<GuestAddr>(a2[3]), dev);
        ++fake(dev).refs;
        return S_OK_HR;
    };
    f.slots[9] = [log](Marshaler&, const u64*, usize) {
        log->push_back("unlock");
        return S_OK_HR;
    };
    f.slots[3] = [log](Marshaler&, const u64*, usize) {
        log->push_back("close");
        return S_OK_HR;
    };
    auto& df = fake(dev);
    auto create = df.slots[5];
    df.slots[5] = [log, create](Marshaler& m, const u64* a2, usize n) {
        log->push_back("CreateTexture2D");
        return create(m, a2, n);
    };
    const GuestAddr ac = create_allocator();
    ASSERT_EQ(a(ac, 3, {gm}), S_OK_HR);
    ASSERT_EQ(a(ac, 7, {1, 1, attributes({{MF_SA_BUFFERS_PER_SAMPLE, 2}}), video_type(kNv12, 176, 144)}), S_OK_HR);
    const std::vector<std::string> want = {"open", "lock block=1", "CreateTexture2D", "CreateTexture2D", "unlock", "close"};
    EXPECT_EQ(*log, want);
    EXPECT_EQ(fake(dev).refs, 1u);  // the lock's device reference was released
    (void)a(ac, 4);
    (void)release(MfIface::VideoSampleAllocatorEx, ac);
}

TEST_P(MfSampleAllocatorTest, OutstandingSamplesOutliveTheAllocator) {
    const GuestAddr dev = bridge->make_device(1);
    const GuestAddr mc = create_manager_with(dev);
    const usize base = mgr.live_object_count();
    const GuestAddr t = video_type(kNv12, 176, 144);
    const GuestAddr ac = create_allocator();
    ASSERT_EQ(a(ac, 3, {mc}), S_OK_HR);
    ASSERT_EQ(a(ac, 7, {2, 2, 0, t}), S_OK_HR);
    GuestAddr s1 = 0, s2 = 0;
    ASSERT_EQ(allocate(ac, s1), S_OK_HR);
    ASSERT_EQ(allocate(ac, s2), S_OK_HR);
    // The guest's last allocator reference goes first: the samples keep it.
    EXPECT_GE(release(MfIface::VideoSampleAllocatorEx, ac), 1u);
    EXPECT_NE(mgr.table().find(ac), std::nullopt);
    // The samples still work.
    const GuestAddr n = alloc(4);
    EXPECT_EQ(hr(MfIface::Sample, s1, slot_of(MfIface::Sample, "GetBufferCount"), {n}), S_OK_HR);
    EXPECT_EQ(rd32(n), 1u);
    release_sample(s1);
    release_sample(s2);
    EXPECT_TRUE(eventually([&] { return mgr.live_object_count() == base + 1; }));  // only the type is left
    EXPECT_EQ(mgr.table().find(ac), std::nullopt);
    (void)release(MfIface::DxgiDeviceManager, mc);
    EXPECT_EQ(fake_refs(dev), 1u);
}

}  // namespace
