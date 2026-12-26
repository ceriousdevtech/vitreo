// SPDX-License-Identifier: LGPL-2.1-only
//
// IMFDXGIDeviceManager and MFCreateDXGIDeviceManager /
// MFLockDXGIDeviceManager / MFUnlockDXGIDeviceManager /
// MFGetDXGIDeviceManageMode, on both bitnesses, against fake D3D11 devices.
//
// The replays rebuild the probe's rows in the probe's order (the sequence of
// tools/oracle_probe/mf_dxgi_probe.c probe_manager and mf_m4_dxgi_probe.c
// probe_manager_refs / probe_manager_lock / probe_manager_mode) and compare
// them line by line with tests/oracle_data/mf_dxgi_probe{64,32}.expected and
// mf_m4_dxgi_probe{64,32}.expected.
#include "fake_d3d11_bridge.hpp"
#include "mf_oracle_replay.hpp"

#include "winapi/media/mfplat/mf_dxgi_exports.hpp"
#include "winapi/media/mfplat/mf_dxgi_manager.hpp"
#include "winapi/media/media_iids.hpp"

#include <cstdarg>
#include <cstdio>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mfdxgi;

namespace {

class MfDxgiManagerTest : public MfPlatformFixture {
protected:
    void SetUp() override {
        MfPlatformFixture::SetUp();
        mgr.runtime().staged_contracts = true;
        bridge = std::make_shared<FakeD3D11Bridge>(*this);
        mgr.services().d3d11 = bridge;
        dx = create_mfplat_dxgi_exports(mgr);
        for (usize i = 0; i < dx.entries.size(); ++i) dx_index[dx.entries[i].name] = i;
    }
    u32 call_dx(const std::string& name, const std::vector<u64>& args) {
        auto it = dx_index.find(name);
        EXPECT_NE(it, dx_index.end()) << name;
        if (it == dx_index.end()) return 0xDEADBEEF;
        place_args_on(cpu, args);
        dx.entries[it->second].handler(marshaler);
        return static_cast<u32>(cpu.gpr.rax);
    }
    /// MFCreateDXGIDeviceManager: the manager cell, @p token set.
    GuestAddr create_manager(u32& token) {
        const GuestAddr t = alloc(4), out = out_ptr();
        EXPECT_EQ(call_dx("MFCreateDXGIDeviceManager", {t, out}), S_OK_HR);
        token = rd32(t);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    u32 m(GuestAddr mgr_cell, u32 slot, std::vector<u64> args = {}) {
        return hr(MfIface::DxgiDeviceManager, mgr_cell, slot, std::move(args));
    }
    // Slots (mfobjects.h): CloseDeviceHandle 3, GetVideoService 4, LockDevice 5,
    // OpenDeviceHandle 6, ResetDevice 7, TestDevice 8, UnlockDevice 9.
    u32 open(GuestAddr mc, u64& h) {
        const GuestAddr out = out_ptr();
        const u32 r = m(mc, 6, {out});
        h = r == S_OK_HR ? rd_ptr(out) : 0;
        return r;
    }
    u32 lock(GuestAddr mc, u64 h, const MfGuid& iid, bool block, GuestAddr* got = nullptr) {
        const GuestAddr out = out_ptr();
        const u32 r = m(mc, 5, {h, put_guid(iid), out, block ? 1u : 0u});
        const GuestAddr p = r == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(out)) : 0;
        if (got) *got = p;
        if (p) {
            EXPECT_GE(fake(p).refs, 1u);
            --fake(p).refs;  // the probe's SAFE_RELEASE
        }
        return r;
    }
    /// The same call from another host thread (a guest thread of its own).
    u32 lock_on_thread(GuestAddr mc, u64 h, bool block, u32 wait_ms, bool& blocked, std::thread& t) {
        auto result = std::make_shared<std::atomic<u32>>(0xCCCCCCCCu);
        auto done = std::make_shared<std::atomic<bool>>(false);
        const GuestAddr riid = put_guid(kIidID3D11Device);
        const GuestAddr out = out_ptr();
        const bool x64 = is64;
        t = std::thread([=, this] {
            const u64 args[5] = {mc, h, riid, out, block ? 1u : 0u};
            const u32 r = call_own_cell(mc, 5, args, 5, x64);
            if (r == S_OK_HR) {
                const GuestAddr p = static_cast<GuestAddr>(is64 ? rd64(out) : rd32(out));
                { std::lock_guard<std::mutex> l(fake_mutex); --fakes.at(p).refs; }
                const u64 un[3] = {mc, h, 0};
                (void)call_own_cell(mc, 9, un, 3, x64);
            }
            result->store(r);
            done->store(true);
        });
        blocked = !eventually([&] { return done->load(); }, static_cast<int>(wait_ms));
        if (blocked) {
            pending_threads.push_back({std::move(t), result, done});
            return 0;
        }
        t.join();
        return result->load();
    }
    u32 unlock_on_thread(GuestAddr mc, u64 h) {
        std::atomic<u32> r{0};
        const bool x64 = is64;
        std::thread t([&] {
            const u64 args[3] = {mc, h, 0};
            r = call_own_cell(mc, 9, args, 3, x64);
        });
        t.join();
        return r;
    }
    void TearDown() override {
        for (auto& p : pending_threads)
            if (p.thread.joinable()) p.thread.join();
        mgr.dxgi().shutdown(marshaler);
        MfPlatformFixture::TearDown();
    }

    // ---- row formatting (mf_probe_common.h) -------------------------------
    static std::string hex8(u32 v) {
        char b[16];
        std::snprintf(b, sizeof b, "%08x", v);
        return b;
    }
    void row(const std::string& n, u32 h) { rows.push_back(n + " -> " + hex8(h)); }
    void rowv(const std::string& n, u32 h, u64 v) { rows.push_back(n + " -> " + hex8(h) + " " + std::to_string(v)); }
    void rowt(const std::string& n, u32 h, const std::string& t) { rows.push_back(n + " -> " + hex8(h) + " " + t); }
    void rows_(const std::string& n, const std::string& t) { rows.push_back(n + ": " + t); }
    static std::string same(GuestAddr a, GuestAddr b) { return a == b ? "same" : "other"; }
    void qi_row(const std::string& prefix, GuestAddr cell, const MfGuid& iid, const char* name) {
        auto [h, p] = qi(MfIface::DxgiDeviceManager, cell, iid);
        row(prefix + " QI " + name, h);
        if (h == S_OK_HR && p) (void)release(MfIface::DxgiDeviceManager, p);
    }
    u32 refcount(GuestAddr fake_obj) { return fake(fake_obj).refs; }

    std::vector<std::string> run_manager_section();
    std::vector<std::string> run_m4_manager_sections();

    struct Pending {
        std::thread thread;
        std::shared_ptr<std::atomic<u32>> result;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<Pending> pending_threads;
    std::shared_ptr<FakeD3D11Bridge> bridge;
    DllExports dx;
    std::map<std::string, usize> dx_index;
    std::vector<std::string> rows;
};

INSTANTIATE_TEST_SUITE_P(Bitness, MfDxgiManagerTest, ::testing::Values(true, false), bits_name);

constexpr MfGuid kIidIMFAttributesG = kIID_IMFAttributes;

// tools/oracle_probe/mf_dxgi_probe.c probe_manager, step by step.
std::vector<std::string> MfDxgiManagerTest::run_manager_section() {
    rows.clear();
    // The probe's g_dev: its creator's reference and the immediate context's.
    const GuestAddr dev = bridge->make_device(2);
    u32 token = 0, token2 = 0;
    const GuestAddr mc = create_manager(token);
    rowt("MFCreateDXGIDeviceManager", S_OK_HR, token ? "token=nonzero" : "token=zero");
    {
        const GuestAddr m2 = create_manager(token2);
        rowt("second manager token", S_OK_HR, token2 == token ? "same" : "different");
        rowt("second manager identity", S_OK_HR, same(mc, m2));
        (void)release(MfIface::DxgiDeviceManager, m2);
    }
    qi_row("manager", mc, kIidIMFDXGIDeviceManager, "IID_IMFDXGIDeviceManager");
    qi_row("manager", mc, kIidIMFGetService, "IID_IMFGetService");
    qi_row("manager", mc, kIidIMFAttributesG, "IID_IMFAttributes");
    u64 h0 = 0, h1 = 0, h2 = 0;
    row("OpenDeviceHandle before ResetDevice", open(mc, h0));
    row("ResetDevice wrong token", m(mc, 7, {dev, token + 1}));
    row("ResetDevice NULL device", m(mc, 7, {0, token}));
    {
        const GuestAddr notdev = make_fake({kIidIMFAttributesG});
        row("ResetDevice non-D3D11 IUnknown", m(mc, 7, {notdev, token}));
    }
    {
        // ID3D10Multithread::SetMultithreadProtected(FALSE) on the device, then
        // ResetDevice: the manager leaves the protection as it is (it makes
        // no ID3D10Multithread call: no slot 5 / 6 reaches the device).
        bridge->protected_flag[dev] = 0;
        const usize before = fake(dev).calls.size();
        row("ResetDevice multithread-unprotected device", m(mc, 7, {dev, token}));
        for (usize i = before; i < fake(dev).calls.size(); ++i) EXPECT_TRUE(fake(dev).calls[i] <= 2) << fake(dev).calls[i];
        rowv("protected after ResetDevice", S_OK_HR, bridge->protected_flag[dev]);
        bridge->protected_flag[dev] = 1;
    }
    row("ResetDevice protected device", m(mc, 7, {dev, token}));
    rowv("device refcount held by manager", S_OK_HR, refcount(dev));
    row("OpenDeviceHandle 1", open(mc, h1));
    row("OpenDeviceHandle 2", open(mc, h2));
    rowv("handles distinct", S_OK_HR, h1 != h2);
    {
        // Deviation: Windows faults on a NULL out.
        u32 jt = 0;
        const GuestAddr junk = create_manager(jt);
        (void)m(junk, 7, {dev, jt});
        row("OpenDeviceHandle(NULL)", m(junk, 6, {0}));
        (void)release(MfIface::DxgiDeviceManager, junk);
    }
    {
        struct S { const MfGuid* iid; const char* name; };
        const MfGuid video = kIidID3D11VideoDevice, ctx = kIidID3D11DeviceContext;
        const S svc[] = {{&kIidID3D11Device, "IID_ID3D11Device"}, {&video, "IID_ID3D11VideoDevice"},
                         {&ctx, "IID_ID3D11DeviceContext"}, {&kIidIDXGIDevice, "IID_IDXGIDevice"},
                         {&kIidID3D10Multithread, "IID_ID3D10Multithread"}, {&kIID_IUnknown, "IID_IUnknown"},
                         {&kIidIMFAttributesG, "IID_IMFAttributes"}};
        for (const S& s : svc) {
            const GuestAddr out = out_ptr();
            const u32 h = m(mc, 4, {h1, put_guid(*s.iid), out});
            const GuestAddr p = h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(out)) : 0;
            rowt(std::string("GetVideoService(") + s.name + ")", h,
                 h == S_OK_HR && s.iid == &kIidID3D11Device ? same(p, dev) : "-");
            if (p) --fake(p).refs;
        }
    }
    row("TestDevice valid", m(mc, 8, {h1}));
    row("TestDevice never-opened handle", m(mc, 8, {0x12345}));
    row("TestDevice NULL", m(mc, 8, {0}));
    row("UnlockDevice without lock", m(mc, 9, {h1, 0}));
    {
        GuestAddr p = 0;
        const u32 h = lock(mc, h1, kIidID3D11Device, false, &p);
        rowt("LockDevice(h1, FALSE)", h, p ? same(p, dev) : "null");
    }
    row("UnlockDevice(h1)", m(mc, 9, {h1, 0}));
    row("nested: LockDevice(h1) 1", lock(mc, h1, kIidID3D11Device, false));
    row("nested: LockDevice(h1) 2", lock(mc, h1, kIidID3D11Device, false));
    row("nested: UnlockDevice(h1) 1", m(mc, 9, {h1, 0}));
    row("nested: UnlockDevice(h1) 2", m(mc, 9, {h1, 0}));
    row("nested: UnlockDevice(h1) 3 unbalanced", m(mc, 9, {h1, 0}));
    row("two handles: LockDevice(h1)", lock(mc, h1, kIidID3D11Device, false));
    row("two handles: LockDevice(h2) same thread", lock(mc, h2, kIidID3D11Device, false));
    row("two handles: UnlockDevice(h2)", m(mc, 9, {h2, 0}));
    row("two handles: UnlockDevice(h1)", m(mc, 9, {h1, 0}));
    row("two handles: UnlockDevice(h1) again", m(mc, 9, {h1, 0}));
    {
        u32 xt = 0;
        const GuestAddr xm = create_manager(xt);
        (void)m(xm, 7, {dev, xt});
        u64 xa = 0, xb = 0;
        (void)open(xm, xa);
        (void)open(xm, xb);
        row("cross-thread: LockDevice(a) main thread", lock(xm, xa, kIidID3D11Device, false));
        bool blocked = false;
        std::thread t;
        const u32 r = lock_on_thread(xm, xb, false, 5000, blocked, t);
        if (!blocked) row("cross-thread: LockDevice(b, FALSE) other thread", r);
        std::thread t2;
        bool blocked2 = false;
        (void)lock_on_thread(xm, xb, true, 200, blocked2, t2);
        rowv("cross-thread: LockDevice(b, TRUE) still blocked after 200 ms", S_OK_HR, blocked2 ? 1 : 0);
        row("cross-thread: UnlockDevice(a) main thread", m(xm, 9, {xa, 0}));
        if (blocked2) {
            Pending& p = pending_threads.back();
            EXPECT_TRUE(eventually([&] { return p.done->load(); }, 5000));
            p.thread.join();
            row("cross-thread: LockDevice(b, TRUE) other thread after unlock", p.result->load());
            pending_threads.pop_back();
        }
        (void)m(xm, 3, {xa});
        (void)m(xm, 3, {xb});
        (void)release(MfIface::DxgiDeviceManager, xm);
    }
    row("UnlockDevice wrong handle", m(mc, 9, {0x12345, 0}));
    (void)lock(mc, h1, kIidID3D11Device, false);
    row("UnlockDevice(fSaveState=TRUE)", m(mc, 9, {h1, 1}));
    {
        const u32 h = lock(mc, h1, kIidID3D11VideoDevice, false);
        row("LockDevice(ID3D11VideoDevice)", h);
        if (h == S_OK_HR) (void)m(mc, 9, {h1, 0});
    }
    {
        const u32 h = lock(mc, h1, kIidIMFAttributesG, false);
        row("LockDevice(IMFAttributes)", h);
        if (h == S_OK_HR) (void)m(mc, 9, {h1, 0});
    }
    {
        const GuestAddr dev2 = bridge->make_device(1);
        row("ResetDevice to a second device", m(mc, 7, {dev2, token}));
        row("TestDevice old handle", m(mc, 8, {h1}));
        const u32 lh = lock(mc, h1, kIidID3D11Device, false);
        row("LockDevice old handle", lh);
        if (lh == S_OK_HR) (void)m(mc, 9, {h1, 0});
        {
            const GuestAddr out = out_ptr();
            const u32 h = m(mc, 4, {h1, put_guid(kIidID3D11Device), out});
            row("GetVideoService old handle", h);
            if (h == S_OK_HR) --fake(static_cast<GuestAddr>(rd_ptr(out))).refs;
        }
        row("CloseDeviceHandle old handle", m(mc, 3, {h1}));
        row("OpenDeviceHandle after reset", open(mc, h1));
        {
            const GuestAddr out = out_ptr();
            const u32 h = m(mc, 4, {h1, put_guid(kIidID3D11Device), out});
            const GuestAddr p = h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(out)) : 0;
            rowt("GetVideoService new handle identity", h, p ? same(p, dev2) : "null");
            if (p) --fake(p).refs;
        }
        (void)m(mc, 7, {dev, token});
        --fake(dev2).refs;  // the probe's Release of dev2
    }
    row("CloseDeviceHandle h2", m(mc, 3, {h2}));
    row("CloseDeviceHandle h2 twice", m(mc, 3, {h2}));
    row("TestDevice closed handle", m(mc, 8, {h2}));
    row("CloseDeviceHandle h1", m(mc, 3, {h1}));
    {
        const GuestAddr mode = alloc(4);
        fill(mode, 4, 0xCC);
        const u32 h = call_dx("MFGetDXGIDeviceManageMode", {mc, mode});
        rows.push_back("MFGetDXGIDeviceManageMode -> " + hex8(h) + " " +
                       (rd32(mode) == 0xCCCCCCCCu ? std::string("unchanged") : std::to_string(rd32(mode))));
    }
    rowv("manager final Release", S_OK_HR, release(MfIface::DxgiDeviceManager, mc));
    {
        const GuestAddr ta = alloc(4), tb = alloc(4), a = out_ptr(), b = out_ptr();
        row("MFLockDXGIDeviceManager", call_dx("MFLockDXGIDeviceManager", {ta, a}));
        const u32 h = call_dx("MFLockDXGIDeviceManager", {tb, b});
        rows.push_back("MFLockDXGIDeviceManager again -> " + hex8(h) + " identity=" +
                       same(static_cast<GuestAddr>(rd_ptr(a)), static_cast<GuestAddr>(rd_ptr(b))) +
                       " token=" + (rd32(ta) == rd32(tb) ? "same" : "different"));
        u64 hp = 0;
        const GuestAddr pa = static_cast<GuestAddr>(rd_ptr(a));
        const u32 oh = open(pa, hp);
        row("platform manager OpenDeviceHandle (no device)", oh);
        if (oh == S_OK_HR) (void)m(pa, 3, {hp});
        (void)release(MfIface::DxgiDeviceManager, pa);
        (void)release(MfIface::DxgiDeviceManager, static_cast<GuestAddr>(rd_ptr(b)));
        row("MFUnlockDXGIDeviceManager", call_dx("MFUnlockDXGIDeviceManager", {}));
        row("MFUnlockDXGIDeviceManager 2", call_dx("MFUnlockDXGIDeviceManager", {}));
        row("MFUnlockDXGIDeviceManager 3 unbalanced", call_dx("MFUnlockDXGIDeviceManager", {}));
        const GuestAddr c = out_ptr();
        row("MFLockDXGIDeviceManager(NULL token)", call_dx("MFLockDXGIDeviceManager", {0, c}));
        (void)release(MfIface::DxgiDeviceManager, static_cast<GuestAddr>(rd_ptr(c)));
        (void)call_dx("MFUnlockDXGIDeviceManager", {});
    }
    return rows;
}

TEST_P(MfDxgiManagerTest, ReplaysTheM0ManagerSection) {
    const Recording r = Recording::load("mf_dxgi_probe", is64 ? 64 : 32);
    auto want = r.section("IMFDXGIDeviceManager");
    // Deviation: Windows faults on OpenDeviceHandle(NULL).
    for (auto& line : want)
        if (line == "OpenDeviceHandle(NULL): exception c0000005") line = "OpenDeviceHandle(NULL) -> 80004003";
    const auto got = run_manager_section();
    ASSERT_EQ(got.size(), want.size());
    for (usize i = 0; i < got.size(); ++i) EXPECT_EQ(got[i], want[i]) << "row " << i;
}

// mf_m4_dxgi_probe.c probe_manager_refs / probe_manager_lock / probe_manager_mode.
std::vector<std::string> MfDxgiManagerTest::run_m4_manager_sections() {
    rows.clear();
    rows.push_back("== Manager refs");
    {
        const GuestAddr d1 = bridge->make_device(1), d2 = bridge->make_device(1);
        rowv("fresh device refcount", S_OK_HR, refcount(d1));
        u32 tok = 0;
        const GuestAddr mc = create_manager(tok);
        row("ResetDevice(d1)", m(mc, 7, {d1, tok}));
        rowv("d1 refcount after ResetDevice", S_OK_HR, refcount(d1));
        row("ResetDevice(d1) again", m(mc, 7, {d1, tok}));
        rowv("d1 refcount after second ResetDevice", S_OK_HR, refcount(d1));
        {
            const GuestAddr out = out_ptr();
            EXPECT_EQ(mgr.runtime().query(marshaler, d1, put_guid(kIidID3D10Multithread), out), S_OK_HR);
            rowv("d1 refcount through ID3D10Multithread", S_OK_HR, refcount(d1));
            (void)mgr.runtime().release(marshaler, static_cast<GuestAddr>(rd_ptr(out)));
        }
        u64 h = 0;
        (void)open(mc, h);
        rowv("d1 refcount with an open handle", S_OK_HR, refcount(d1));
        {
            const GuestAddr out = out_ptr();
            (void)m(mc, 5, {h, put_guid(kIidID3D11Device), out, 0});
            rowv("d1 refcount while locked (one out ref)", S_OK_HR, refcount(d1));
            --fake(d1).refs;
            (void)m(mc, 9, {h, 0});
        }
        (void)m(mc, 3, {h});
        row("ResetDevice(d2)", m(mc, 7, {d2, tok}));
        rowv("d1 refcount after ResetDevice(d2)", S_OK_HR, refcount(d1));
        rowv("d2 refcount after ResetDevice(d2)", S_OK_HR, refcount(d2));
        rowv("manager final Release", S_OK_HR, release(MfIface::DxgiDeviceManager, mc));
        rowv("d2 refcount after manager release", S_OK_HR, refcount(d2));
        u32 ta = 0, tb = 0, tc = 0, te = 0;
        const GuestAddr a = create_manager(ta), b = create_manager(tb), c = create_manager(tc);
        rowt("token across 3 managers", S_OK_HR, ta == tb && tb == tc ? "same" : "other");
        (void)release(MfIface::DxgiDeviceManager, a);
        (void)release(MfIface::DxgiDeviceManager, b);
        (void)release(MfIface::DxgiDeviceManager, c);
        const GuestAddr e = create_manager(te);
        rowt("token after all managers released", S_OK_HR, te == ta ? "same" : "other");
        (void)release(MfIface::DxgiDeviceManager, e);
    }
    rows.push_back("== Manager lock and device lock");
    {
        const GuestAddr d = bridge->make_device(1);
        u32 tok = 0;
        const GuestAddr mc = create_manager(tok);
        (void)m(mc, 7, {d, tok});
        u64 ha = 0, hb = 0;
        (void)open(mc, ha);
        (void)open(mc, hb);
        const usize calls_before = fake(d).calls.size();
        row("LockDevice(a) main thread", lock(mc, ha, kIidID3D11Device, false));
        // The manager's lock is its own: it never enters the device's
        // ID3D10Multithread critical section (slots 3 / 4).
        bool entered = false;
        for (usize i = calls_before; i < fake(d).calls.size(); ++i)
            entered = entered || fake(d).calls[i] == 3 || fake(d).calls[i] == 4;
        rowt("other thread ID3D10Multithread Enter while LockDevice held", S_OK_HR, entered ? "blocks" : "returns");
        row("UnlockDevice(a)", m(mc, 9, {ha, 0}));
        row("LockDevice(a, IMFAttributes)", lock(mc, ha, kIidIMFAttributesG, false));
        bool blocked = false;
        std::thread t;
        u32 r = lock_on_thread(mc, hb, false, 2000, blocked, t);
        if (blocked) rows_("other thread LockDevice(b, FALSE) after failed lock", "blocks");
        else row("other thread LockDevice(b, FALSE) after failed lock", r);
        row("UnlockDevice(a) after failed lock", m(mc, 9, {ha, 0}));
        row("LockDevice(a, NULL out)", m(mc, 5, {ha, put_guid(kIidID3D11Device), 0, 0}));
        r = lock_on_thread(mc, hb, false, 2000, blocked, t);
        if (blocked) rows_("other thread LockDevice(b) after NULL-out lock", "blocks");
        else row("other thread LockDevice(b) after NULL-out lock", r);
        row("UnlockDevice(a) after NULL-out lock", m(mc, 9, {ha, 0}));
        row("LockDevice(a) before close", lock(mc, ha, kIidID3D11Device, false));
        row("CloseDeviceHandle(a) while locked", m(mc, 3, {ha}));
        row("LockDevice(a) after close", lock(mc, ha, kIidID3D11Device, false));
        r = lock_on_thread(mc, hb, false, 2000, blocked, t);
        if (blocked) rows_("other thread LockDevice(b) after locked handle closed", "blocks");
        else row("other thread LockDevice(b) after locked handle closed", r);
        (void)open(mc, ha);
        row("LockDevice(a2) main thread", lock(mc, ha, kIidID3D11Device, false));
        row("other thread UnlockDevice(a2)", unlock_on_thread(mc, ha));
        r = lock_on_thread(mc, hb, false, 2000, blocked, t);
        if (blocked) rows_("other thread LockDevice(b) after foreign unlock", "blocks");
        else row("other thread LockDevice(b) after foreign unlock", r);
        row("UnlockDevice(a2) main thread", m(mc, 9, {ha, 0}));
        (void)m(mc, 3, {ha});
        (void)m(mc, 3, {hb});
        (void)release(MfIface::DxgiDeviceManager, mc);
    }
    rows.push_back("== Manager mode");
    {
        u32 tok = 0;
        const GuestAddr mc = create_manager(tok);
        const GuestAddr notm = make_fake({kIidIMFAttributesG});
        const GuestAddr mode = alloc(4);
        const auto mode_row = [&](const std::string& n, u32 h) {
            rows.push_back(n + " -> " + hex8(h) + " " +
                           (rd32(mode) == 0xCCCCCCCCu ? std::string("unchanged") : std::to_string(rd32(mode))));
        };
        fill(mode, 4, 0xCC);
        mode_row("mode of a manager without a device", call_dx("MFGetDXGIDeviceManageMode", {mc, mode}));
        fill(mode, 4, 0xCC);
        mode_row("mode of a non-manager IUnknown", call_dx("MFGetDXGIDeviceManageMode", {notm, mode}));
        row("mode with NULL mode", call_dx("MFGetDXGIDeviceManageMode", {mc, 0}));
        row("mode of NULL manager", call_dx("MFGetDXGIDeviceManageMode", {0, mode}));
        (void)release(MfIface::DxgiDeviceManager, mc);
    }
    return rows;
}

TEST_P(MfDxgiManagerTest, ReplaysTheM4ManagerSections) {
    const Recording r = Recording::load("mf_m4_dxgi_probe", is64 ? 64 : 32);
    std::vector<std::string> want;
    for (const char* s : {"Manager refs", "Manager lock and device lock", "Manager mode"}) {
        want.push_back(std::string("== ") + s);
        for (const auto& l : r.section(s)) want.push_back(l);
    }
    const auto got = run_m4_manager_sections();
    ASSERT_EQ(got.size(), want.size());
    for (usize i = 0; i < got.size(); ++i) EXPECT_EQ(got[i], want[i]) << "row " << i;
}

TEST_P(MfDxgiManagerTest, BlockingLockWaitsForTheOtherThread) {
    // mf_dxgi_probe: "cross-thread: LockDevice(b, TRUE) still blocked after 200 ms -> 00000000 1",
    // then "... other thread after unlock -> 00000000".
    const GuestAddr d = bridge->make_device(1);
    u32 tok = 0;
    const GuestAddr mc = create_manager(tok);
    ASSERT_EQ(m(mc, 7, {d, tok}), S_OK_HR);
    u64 ha = 0, hb = 0;
    ASSERT_EQ(open(mc, ha), S_OK_HR);
    ASSERT_EQ(open(mc, hb), S_OK_HR);
    ASSERT_EQ(lock(mc, ha, kIidID3D11Device, false), S_OK_HR);
    bool blocked = false;
    std::thread t;
    (void)lock_on_thread(mc, hb, true, 200, blocked, t);
    ASSERT_TRUE(blocked);
    EXPECT_EQ(m(mc, 9, {ha, 0}), S_OK_HR);
    Pending& p = pending_threads.back();
    ASSERT_TRUE(eventually([&] { return p.done->load(); }, 5000));
    p.thread.join();
    EXPECT_EQ(p.result->load(), S_OK_HR);
    pending_threads.pop_back();
    (void)release(MfIface::DxgiDeviceManager, mc);
}

TEST_P(MfDxgiManagerTest, ReleasingTheLastReferenceReleasesTheDevice) {
    const GuestAddr d = bridge->make_device(1);
    u32 tok = 0;
    const usize base = mgr.live_object_count();
    const GuestAddr mc = create_manager(tok);
    ASSERT_EQ(m(mc, 7, {d, tok}), S_OK_HR);
    EXPECT_EQ(fake_refs(d), 2u);
    u64 h = 0;
    ASSERT_EQ(open(mc, h), S_OK_HR);
    EXPECT_EQ(release(MfIface::DxgiDeviceManager, mc), 0u);
    EXPECT_EQ(fake_refs(d), 1u);  // the creator's only
    EXPECT_EQ(mgr.live_object_count(), base);
    EXPECT_EQ(fake_calls_after_free(d), 0u);
}

TEST_P(MfDxgiManagerTest, HandlesArePointerSizedAndDistinct) {
    const GuestAddr d = bridge->make_device(1);
    u32 tok = 0;
    const GuestAddr mc = create_manager(tok);
    ASSERT_EQ(m(mc, 7, {d, tok}), S_OK_HR);
    std::set<u64> seen;
    for (int i = 0; i < 8; ++i) {
        const GuestAddr out = alloc(8);
        fill(out, 8, 0xCC);
        ASSERT_EQ(m(mc, 6, {out}), S_OK_HR);
        const u64 h = rd_ptr(out);
        EXPECT_NE(h, 0u);
        EXPECT_TRUE(seen.insert(h).second);
        if (!is64) EXPECT_EQ(memory.read_u32(out + 4).value(), 0xCCCCCCCCu);  // x86 HANDLE is 4 bytes
        EXPECT_EQ(m(mc, 3, {h}), S_OK_HR);
    }
    // Closed handles are never reused.
    const GuestAddr out = alloc(8);
    ASSERT_EQ(m(mc, 6, {out}), S_OK_HR);
    EXPECT_EQ(seen.count(rd_ptr(out)), 0u);
    (void)release(MfIface::DxgiDeviceManager, mc);
}

TEST_P(MfDxgiManagerTest, StagedExportsOnly) {
    // mfapi.h prototypes; x86 bytes from the import library (mf_export_table.inc).
    const std::map<std::string, u16> want = {{"MFCreateDXGIDeviceManager", 8},
                                             {"MFLockDXGIDeviceManager", 8},
                                             {"MFUnlockDXGIDeviceManager", 0},
                                             {"MFGetDXGIDeviceManageMode", 8}};
    for (const auto& [name, bytes] : want) {
        auto it = dx_index.find(name);
        ASSERT_NE(it, dx_index.end()) << name;
        EXPECT_EQ(dx.entries[it->second].stdcall_bytes, bytes) << name;
    }
    // The live table still refuses: no M4 handler behind it.
    const GuestAddr t = alloc(4), out = out_ptr();
    EXPECT_NE(static_cast<u32>(call_export("MFCreateDXGIDeviceManager", {t, out})), S_OK_HR);
}

}  // namespace
