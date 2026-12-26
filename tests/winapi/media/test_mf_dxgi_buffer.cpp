// SPDX-License-Identifier: LGPL-2.1-only
//
// IMFDXGIBuffer / MFCreateDXGISurfaceBuffer and the DX9 <-> DXGI format maps,
// on both bitnesses, over FakeD3D11Bridge textures.
//
// The replays rebuild the probe's rows in the probe's order
// (tools/oracle_probe/mf_dxgi_probe.c probe_dxgi_buffer, mf_m4_dxgi_probe.c
// probe_dxgi_buffer_more / _p010 / _storage / probe_format_maps) and compare
// them line by line with the recordings. A texture's pixels are the fake's
// host bytes; "CreateTexture2D" rows are the fake device's guest creation
// rules, which model what the winoracle adapter refused (NV12 DECODER, NV12
// arrays).
#include "fake_d3d11_bridge.hpp"
#include "mf_oracle_replay.hpp"

#include "winapi/media/mfplat/mf_dxgi_buffer.hpp"
#include "winapi/media/mfplat/mf_dxgi_exports.hpp"
#include "winapi/media/media_iids.hpp"

#include <cstdio>
#include <thread>
#include <cctype>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mfdxgi;

namespace {

constexpr MfGuid kIidAttributes = kIID_IMFAttributes;
constexpr MfGuid kProbeKey = mf_guid(0x7a1c0101, 0x2222, 0x4b4b, 0x9c, 0x9c, 1, 2, 3, 4, 5, 6);
constexpr MfGuid kMissingKey = mf_guid(0x7a1c0102, 0x2222, 0x4b4b, 0x9c, 0x9c, 1, 2, 3, 4, 5, 7);
constexpr MfGuid kKeyA = mf_guid(0x7a1c0401, 0x4444, 0x4d4d, 0x9e, 0x9e, 1, 2, 3, 4, 5, 6);
constexpr u32 kBgra = 87, kNv12 = 103, kP010 = 104;

int read_barcode(const u8* y, i64 pitch, u32 width, bool p010 = false) {
    if (y == nullptr || width < 144) return -1;
    int v = 0;
    for (int i = 0; i < 8; ++i) {
        unsigned sum = 0;
        for (int r = 4; r < 12; ++r)
            for (int c = 0; c < 8; ++c)
                sum += p010 ? y[r * pitch + 2 * (16 + 16 * i + 4 + c) + 1] : y[r * pitch + 16 + 16 * i + 4 + c];
        sum /= 64;
        if (sum > 160) v |= 1 << i;
        else if (sum >= 96) return -1;
    }
    return v;
}

class MfDxgiBufferTest : public MfPlatformFixture {
protected:
    void SetUp() override {
        MfPlatformFixture::SetUp();
        mgr.runtime().staged_contracts = true;
        bridge = std::make_shared<FakeD3D11Bridge>(*this);
        mgr.services().d3d11 = bridge;
        dx = create_mfplat_dxgi_exports(mgr);
        for (usize i = 0; i < dx.entries.size(); ++i) dx_index[dx.entries[i].name] = i;
        dev = bridge->make_device(2);
    }
    u32 call_dx(const std::string& name, const std::vector<u64>& args) {
        auto it = dx_index.find(name);
        EXPECT_NE(it, dx_index.end()) << name;
        if (it == dx_index.end()) return 0xDEADBEEF;
        place_args_on(cpu, args);
        dx.entries[it->second].handler(marshaler);
        return static_cast<u32>(cpu.gpr.rax);
    }
    /// The fake device's CreateTexture2D (what winoracle's adapter accepted).
    GuestAddr guest_create(u32 fmt, u32 w, u32 h, u32 array, u32 usage, u32 bind, u32 cpu_access, u32& h_out) {
        const bool planar = fmt == kNv12 || fmt == kP010;
        if (planar && ((bind & kBindDecoder) != 0 || array != 1)) {
            h_out = E_INVALIDARG_HR;  // recorded "CreateTexture2D NV12 176x144 DECODER / array 4 -> 80070057"
            return 0;
        }
        h_out = S_OK_HR;
        return bridge->make_texture(dev, MfTextureDesc{w, h, 1, array, fmt, usage, bind, cpu_access, 0});
    }
    u32 create_buffer(const MfGuid& riid, GuestAddr tex, u32 sub, bool bu, GuestAddr& mb) {
        const GuestAddr out = out_ptr();
        const u32 h = call_dx("MFCreateDXGISurfaceBuffer", {put_guid(riid), tex, sub, bu ? 1u : 0u, out});
        mb = h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(out)) : 0;
        return h;
    }
    GuestAddr face(GuestAddr mb, MfIface iface, const MfGuid& iid) {
        auto [h, p] = qi(MfIface::MediaBuffer, mb, iid);
        EXPECT_EQ(h, S_OK_HR);
        return p;
    }
    void drop(MfIface iface, GuestAddr cell) {
        if (cell) (void)release(iface, cell);
    }
    // IMF2DBuffer::Lock2D: {hr, scan0, pitch}.
    std::tuple<u32, GuestAddr, i32> lock2d(GuestAddr b2) {
        const GuestAddr s = out_ptr(), p = alloc(4);
        const u32 h = hr(MfIface::Buffer2D2, b2, 3, {s, p});
        return {h, h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(s)) : 0, static_cast<i32>(rd32(p))};
    }
    std::tuple<u32, GuestAddr, i32, u32> lock2dsize(GuestAddr b22, u32 flags) {
        const GuestAddr s = out_ptr(), p = alloc(4), st = out_ptr(), len = alloc(4);
        const u32 h = hr(MfIface::Buffer2D2, b22, 10, {flags, s, p, st, len});
        return {h, h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(s)) : 0, static_cast<i32>(rd32(p)), rd32(len)};
    }
    std::tuple<u32, GuestAddr, u32, u32> lock1d(GuestAddr mb) {
        const GuestAddr p = out_ptr(), mx = alloc(4), cu = alloc(4);
        const u32 h = hr(MfIface::MediaBuffer, mb, 3, {p, mx, cu});
        return {h, h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(p)) : 0, rd32(mx), rd32(cu)};
    }
    void write_barcode(GuestAddr y, i64 pitch, int value, bool p010 = false) {
        for (int i = 0; i < 8; ++i)
            for (int r = 0; r < 16; ++r)
                for (int c = 0; c < 16; ++c) {
                    const u8 v = static_cast<u8>((value >> i) & 1 ? 235 : 16);
                    if (p010) {
                        const u8 sample[2] = {0, v};
                        (void)memory.write_bytes(y + r * pitch + 2 * (16 + 16 * i + c), sample, 2);
                    } else {
                        (void)memory.write_bytes(y + r * pitch + 16 + 16 * i + c, &v, 1);
                    }
                }
    }
    int guest_barcode(GuestAddr y, i64 pitch, u32 width, bool p010 = false) {
        const auto b = read_bytes(y, static_cast<usize>(pitch) * 16);
        return read_barcode(b.data(), pitch, width, p010);
    }
    int texture_barcode(GuestAddr tex, u32 sub = 0) {
        auto& t = bridge->texture(tex);
        const u32 bpp = FakeD3D11Bridge::bytes_per_pixel(t.desc.format);
        const u8* y = t.bytes.data() + FakeD3D11Bridge::sub_offset(t.desc, sub);
        return read_barcode(y, i64{t.desc.width} * bpp, t.desc.width, t.desc.format == kP010);
    }
    void texture_fill_barcode(GuestAddr tex, int value) {
        auto& t = bridge->texture(tex);
        std::fill(t.bytes.begin(), t.bytes.end(), 0);
        for (int i = 0; i < 8; ++i)
            for (int r = 0; r < 16; ++r)
                for (int c = 0; c < 16; ++c)
                    t.bytes[r * t.desc.width + 16 + 16 * i + c] = static_cast<u8>((value >> i) & 1 ? 235 : 16);
    }

    // ---- rows (mf_probe_common.h) ------------------------------------------
    static std::string hex8(u32 v) {
        char b[16];
        std::snprintf(b, sizeof b, "%08x", v);
        return b;
    }
    void row(const std::string& n, u32 h) { rows.push_back(n + " -> " + hex8(h)); }
    void rowv(const std::string& n, u32 h, u64 v) {
        rows.push_back(n + " -> " + hex8(h) + " " + (v == 0xCCCCu || v == 0xCCCCCCCCu ? "unchanged" : std::to_string(v)));
    }
    void rowi(const std::string& n, u32 h, i64 v) { rows.push_back(n + " -> " + hex8(h) + " " + std::to_string(v)); }
    void rowt(const std::string& n, u32 h, const std::string& t) { rows.push_back(n + " -> " + hex8(h) + " " + t); }
    static std::string same(GuestAddr a, GuestAddr b) { return a == b ? "same" : "other"; }

    void dxgi_buffer_rows(const std::string& name, GuestAddr t, u32 sub, bool bu);
    std::vector<std::string> run_m0_section();
    std::vector<std::string> run_m4_sections();

    std::shared_ptr<FakeD3D11Bridge> bridge;
    GuestAddr dev{0};
    DllExports dx;
    std::map<std::string, usize> dx_index;
    std::vector<std::string> rows;
    static constexpr u32 kBindDecoder = 0x200, kBindSrv = 0x8, kBindRt = 0x20;
};

INSTANTIATE_TEST_SUITE_P(Bitness, MfDxgiBufferTest, ::testing::Values(true, false), bits_name);

// mf_dxgi_probe.c dxgi_buffer_rows.
void MfDxgiBufferTest::dxgi_buffer_rows(const std::string& name, GuestAddr t, u32 sub, bool bu) {
    GuestAddr mb = 0;
    const u32 h = create_buffer(kIidID3D11Texture2D, t, sub, bu, mb);
    row(name + " MFCreateDXGISurfaceBuffer(sub=" + std::to_string(sub) + ", bu=" + (bu ? "1" : "0") + ")", h);
    if (h != S_OK_HR) return;
    const GuestAddr db = face(mb, MfIface::DxgiBuffer, kIidIMFDXGIBuffer);
    for (auto [iid, n] : {std::pair{kIidID3D11Texture2D, "ID3D11Texture2D"}, std::pair{kIidID3D11Resource, "ID3D11Resource"},
                          std::pair{kIID_IUnknown, "IUnknown"}}) {
        const GuestAddr out = out_ptr();
        const u32 r = hr(MfIface::DxgiBuffer, db, 3, {put_guid(iid), out});
        const GuestAddr p = r == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(out)) : 0;
        rowt(name + " GetResource(" + n + ")", r, same(p, t));
        if (p) --fake(p).refs;
    }
    {
        const GuestAddr out = out_ptr();
        row(name + " GetResource(IMFAttributes)", hr(MfIface::DxgiBuffer, db, 3, {put_guid(kIidAttributes), out}));
    }
    {
        const GuestAddr v = alloc(4);
        fill(v, 4, 0xCC);
        const u32 r = hr(MfIface::DxgiBuffer, db, 4, {v});
        rowv(name + " GetSubresourceIndex", r, rd32(v));
        fill(v, 4, 0xCC);
        rowv(name + " GetMaxLength", hr(MfIface::MediaBuffer, mb, 7, {v}), rd32(v));
        fill(v, 4, 0xCC);
        rowv(name + " GetCurrentLength", hr(MfIface::MediaBuffer, mb, 5, {v}), rd32(v));
    }
    for (auto [iid, n] : {std::pair{kIidIMF2DBuffer, "IID_IMF2DBuffer"}, std::pair{kIidIMF2DBuffer2, "IID_IMF2DBuffer2"}}) {
        auto [r, p] = qi(MfIface::MediaBuffer, mb, iid);
        row(name + " QI " + n, r);
        drop(MfIface::Buffer2D2, p);
    }
    {
        const GuestAddr b2 = face(mb, MfIface::Buffer2D2, kIidIMF2DBuffer);
        const GuestAddr cl = alloc(4), ic = alloc(4);
        const u32 hc = hr(MfIface::Buffer2D2, b2, 7, {cl});
        const u32 hi = hr(MfIface::Buffer2D2, b2, 6, {ic});
        auto [r, s0, pitch] = lock2d(b2);
        char line[200];
        std::snprintf(line, sizeof line, "%s Lock2D -> %08x pitch=%d contig=%08x:%u iscontig=%08x:%d", name.c_str(), r,
                      pitch, hc, rd32(cl), hi, static_cast<int>(rd32(ic)));
        rows.push_back(line);
        if (r == S_OK_HR) {
            if (std::abs(pitch) >= 144) write_barcode(pitch < 0 ? s0 + pitch * 15 : s0, pitch, 0);
            (void)hr(MfIface::Buffer2D2, b2, 4, {});
        }
        drop(MfIface::Buffer2D2, b2);
        auto [lr, lp, lmax, lcur] = lock1d(mb);
        rows.push_back(name + " Lock -> " + hex8(lr) + " max=" + std::to_string(lmax) + " cur=" + std::to_string(lcur));
        if (lr == S_OK_HR) (void)hr(MfIface::MediaBuffer, mb, 4, {});
    }
    {
        const GuestAddr a = make_fake({kIidAttributes});
        const GuestAddr key = put_guid(kProbeKey), missing = put_guid(kMissingKey);
        row(name + " SetUnknown(probe key)", hr(MfIface::DxgiBuffer, db, 6, {key, a}));
        GuestAddr out = out_ptr();
        u32 r = hr(MfIface::DxgiBuffer, db, 5, {key, put_guid(kIidAttributes), out});
        const GuestAddr p = r == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(out)) : 0;
        rowt(name + " GetUnknown(probe key)", r, same(p, a));
        if (p) --fake(p).refs;
        out = out_ptr();
        row(name + " GetUnknown(missing key)", hr(MfIface::DxgiBuffer, db, 5, {missing, put_guid(kIID_IUnknown), out}));
        row(name + " SetUnknown(probe key, NULL)", hr(MfIface::DxgiBuffer, db, 6, {key, 0}));
        out = out_ptr();
        row(name + " GetUnknown after NULL", hr(MfIface::DxgiBuffer, db, 5, {key, put_guid(kIID_IUnknown), out}));
        row(name + " SetUnknown twice: first", hr(MfIface::DxgiBuffer, db, 6, {key, a}));
        row(name + " SetUnknown twice: second", hr(MfIface::DxgiBuffer, db, 6, {key, a}));
        --fake(a).refs;
    }
    drop(MfIface::DxgiBuffer, db);
    drop(MfIface::MediaBuffer, mb);
}

std::vector<std::string> MfDxgiBufferTest::run_m0_section() {
    rows.clear();
    u32 h = 0;
    GuestAddr t = guest_create(kNv12, 176, 144, 1, 0, kBindSrv, 0, h);
    row("CreateTexture2D NV12 176x144 SHADER_RESOURCE", h);
    dxgi_buffer_rows("nv12", t, 0, false);
    {
        GuestAddr mb = 0;
        (void)create_buffer(kIidID3D11Texture2D, t, 0, false, mb);
        const GuestAddr b2 = face(mb, MfIface::Buffer2D2, kIidIMF2DBuffer);
        auto [r, s0, pitch] = lock2d(b2);
        if (r == S_OK_HR) {
            write_barcode(s0, pitch, 201);
            (void)hr(MfIface::Buffer2D2, b2, 4, {});
        }
        rowi("Lock2D write barcode 201 then texture barcode", r, texture_barcode(t));
        const GuestAddr b22 = face(mb, MfIface::Buffer2D2, kIidIMF2DBuffer2);
        {
            auto [r2, s, p, len] = lock2dsize(b22, kLockFlagsRead);
            if (r2 == S_OK_HR) {
                write_barcode(s, p, 33);
                (void)hr(MfIface::Buffer2D2, b22, 4, {});
            }
            rows.push_back("Lock2DSize(Read) write 33 then texture barcode -> " + hex8(r2) + " " +
                           std::to_string(texture_barcode(t)) + " len=" + std::to_string(len));
        }
        {
            auto [r2, s, p, len] = lock2dsize(b22, kLockFlagsWrite);
            if (r2 == S_OK_HR) {
                write_barcode(s, p, 34);
                (void)hr(MfIface::Buffer2D2, b22, 4, {});
            }
            rowi("Lock2DSize(Write) write 34 then texture barcode", r2, texture_barcode(t));
        }
        drop(MfIface::Buffer2D2, b22);
        {
            auto [r2, lp, mx, cu] = lock1d(mb);
            if (r2 == S_OK_HR) {
                write_barcode(lp, 176, 55);
                (void)hr(MfIface::MediaBuffer, mb, 4, {});
            }
            rowi("Lock (1D) write barcode 55 at pitch 176 then texture barcode", r2, texture_barcode(t));
        }
        drop(MfIface::Buffer2D2, b2);
        drop(MfIface::MediaBuffer, mb);
    }
    dxgi_buffer_rows("nv12 bottom-up", t, 0, true);
    --fake(t).refs;
    t = guest_create(kNv12, 176, 144, 1, 0, kBindDecoder, 0, h);
    row("CreateTexture2D NV12 176x144 DECODER", h);
    if (t) dxgi_buffer_rows("nv12 decoder", t, 0, false);
    t = guest_create(kBgra, 64, 64, 1, 0, kBindSrv | kBindRt, 0, h);
    row("CreateTexture2D BGRA 64x64", h);
    dxgi_buffer_rows("bgra", t, 0, false);
    dxgi_buffer_rows("bgra bottom-up", t, 0, true);
    t = guest_create(kNv12, 176, 144, 4, 0, kBindSrv, 0, h);
    row("CreateTexture2D NV12 176x144 array 4", h);
    t = guest_create(kBgra, 176, 144, 4, 0, kBindSrv | kBindRt, 0, h);
    row("CreateTexture2D BGRA 176x144 array 4", h);
    for (u32 s : {0u, 3u, 4u}) dxgi_buffer_rows("bgra array", t, s, false);
    for (u32 s : {0u, 3u}) {
        GuestAddr mb = 0;
        const u32 r = create_buffer(kIidID3D11Texture2D, t, s, false, mb);
        const GuestAddr b2 = r == S_OK_HR ? face(mb, MfIface::Buffer2D2, kIidIMF2DBuffer) : 0;
        auto [lr, s0, pitch] = lock2d(b2);
        if (lr == S_OK_HR) {
            write_barcode(s0, pitch, 100 + static_cast<int>(s));
            (void)hr(MfIface::Buffer2D2, b2, 4, {});
        }
        char line[200];
        std::snprintf(line, sizeof line,
                      "bgra array sub=%u Lock2D write barcode %u -> %08x pitch=%d slice barcodes 0..3=%d,%d,%d,%d", s,
                      100 + s, lr, pitch, texture_barcode(t, 0), texture_barcode(t, 1), texture_barcode(t, 2),
                      texture_barcode(t, 3));
        rows.push_back(line);
        drop(MfIface::Buffer2D2, b2);
        drop(MfIface::MediaBuffer, mb);
    }
    {
        GuestAddr mb = 0;
        (void)create_buffer(kIidID3D11Texture2D, t, 3, false, mb);
        const GuestAddr b2 = face(mb, MfIface::Buffer2D2, kIidIMF2DBuffer);
        auto [lr, s0, pitch] = lock2d(b2);
        rowi("bgra array sub=3 Lock2D read barcode", lr, lr == S_OK_HR ? guest_barcode(s0, pitch, 176 * 4) : -9);
        if (lr == S_OK_HR) (void)hr(MfIface::Buffer2D2, b2, 4, {});
        drop(MfIface::Buffer2D2, b2);
        drop(MfIface::MediaBuffer, mb);
    }
    t = guest_create(kNv12, 176, 144, 1, 3, 0, 0x30000, h);
    row("CreateTexture2D NV12 176x144 STAGING", h);
    dxgi_buffer_rows("nv12 staging", t, 0, false);
    {
        GuestAddr mb = 0;
        const GuestAddr a = make_fake({kIidAttributes});
        row("MFCreateDXGISurfaceBuffer(non-texture)", create_buffer(kIidID3D11Texture2D, a, 0, false, mb));
        row("MFCreateDXGISurfaceBuffer(NULL)", create_buffer(kIidID3D11Texture2D, 0, 0, false, mb));
    }
    return rows;
}

TEST_P(MfDxgiBufferTest, ReplaysTheM0BufferSection) {
    const Recording r = Recording::load("mf_dxgi_probe", is64 ? 64 : 32);
    const auto want = r.section("IMFDXGIBuffer");
    const auto got = run_m0_section();
    ASSERT_EQ(got.size(), want.size());
    for (usize i = 0; i < got.size(); ++i) EXPECT_EQ(got[i], want[i]) << "row " << i;
}

// mf_m4_dxgi_probe.c probe_dxgi_buffer_more / _p010 / _storage.
std::vector<std::string> MfDxgiBufferTest::run_m4_sections() {
    rows.clear();
    rows.push_back("== DXGI buffer more");
    u32 h = 0;
    GuestAddr t = guest_create(kNv12, 176, 144, 1, 0, kBindSrv, 0, h);
    {
        struct R { MfGuid iid; const char* n; };
        const R riids[] = {{kIidID3D11Texture2D, "IID_ID3D11Texture2D"}, {kIidID3D11Resource, "IID_ID3D11Resource"},
                           {kIID_IUnknown, "IID_IUnknown"}, {kIidIDXGISurface, "{cafcb56c-6ac3-4889-bf47-9e23bbd260ec}"},
                           {kIidAttributes, "IID_IMFAttributes"}};
        for (const R& r : riids) {
            GuestAddr mb = 0;
            row(std::string("MFCreateDXGISurfaceBuffer(riid=") + r.n + ")", create_buffer(r.iid, t, 0, false, mb));
            drop(MfIface::MediaBuffer, mb);
        }
    }
    {
        const GuestAddr arr = guest_create(kBgra, 64, 64, 4, 0, kBindSrv | kBindRt, 0, h);
        GuestAddr mb = 0;
        row("bgra array 4 MFCreateDXGISurfaceBuffer(sub=100)", create_buffer(kIidID3D11Texture2D, arr, 100, false, mb));
        const GuestAddr b2 = face(mb, MfIface::Buffer2D2, kIidIMF2DBuffer);
        auto [lr, s0, pitch] = lock2d(b2);
        row("bgra array 4 sub=100 Lock2D", lr);
        if (lr == S_OK_HR) (void)hr(MfIface::Buffer2D2, b2, 4, {});
        drop(MfIface::Buffer2D2, b2);
        drop(MfIface::MediaBuffer, mb);
    }
    for (auto [w, hh] : {std::pair{200u, 144u}, std::pair{176u, 146u}}) {
        const GuestAddr tt = guest_create(kNv12, w, hh, 1, 0, kBindSrv, 0, h);
        row("CreateTexture2D NV12 " + std::to_string(w) + "x" + std::to_string(hh), h);
        GuestAddr mb = 0;
        (void)create_buffer(kIidID3D11Texture2D, tt, 0, false, mb);
        const GuestAddr v = alloc(4), c = alloc(4);
        (void)hr(MfIface::MediaBuffer, mb, 7, {v});
        const GuestAddr b2 = face(mb, MfIface::Buffer2D2, kIidIMF2DBuffer);
        (void)hr(MfIface::Buffer2D2, b2, 7, {c});
        auto [lr, s0, pitch] = lock2d(b2);
        rows.push_back("nv12 " + std::to_string(w) + "x" + std::to_string(hh) + " GetMaxLength=" + std::to_string(rd32(v)) +
                       " contig=" + std::to_string(rd32(c)) + " Lock2D -> " + hex8(lr) + " pitch=" + std::to_string(pitch));
        if (lr == S_OK_HR) (void)hr(MfIface::Buffer2D2, b2, 4, {});
        drop(MfIface::Buffer2D2, b2);
        drop(MfIface::MediaBuffer, mb);
    }
    GuestAddr mb = 0;
    (void)create_buffer(kIidID3D11Texture2D, t, 0, false, mb);
    {
        const GuestAddr b2 = face(mb, MfIface::Buffer2D2, kIidIMF2DBuffer);
        const GuestAddr b22 = face(mb, MfIface::Buffer2D2, kIidIMF2DBuffer2);
        {
            const GuestAddr s = out_ptr(), p = alloc(4);
            row("GetScanline0AndPitch unlocked", hr(MfIface::Buffer2D2, b2, 5, {s, p}));
        }
        auto [lr, s0, pitch] = lock2d(b2);
        {
            const GuestAddr s = out_ptr(), p = alloc(4);
            const u32 r = hr(MfIface::Buffer2D2, b2, 5, {s, p});
            rows.push_back("GetScanline0AndPitch while Lock2D held -> " + hex8(r) + " same_scan0=" +
                           (rd_ptr(s) == s0 ? "1" : "0") + " pitch=" + std::to_string(static_cast<i32>(rd32(p))));
        }
        (void)hr(MfIface::Buffer2D2, b2, 4, {});
        const GuestAddr v = alloc(4);
        fill(v, 4, 7);
        rowv("IsContiguousFormat", hr(MfIface::Buffer2D2, b2, 6, {v}), rd32(v));
        rowv("GetContiguousLength", hr(MfIface::Buffer2D2, b2, 7, {v}), rd32(v));
        texture_fill_barcode(t, 77);
        const GuestAddr buf = alloc(38016 + 64);
        row("ContiguousCopyTo(short buffer 38015)", hr(MfIface::Buffer2D2, b2, 8, {buf, 38015}));
        u32 r = hr(MfIface::Buffer2D2, b2, 8, {buf, 38016});
        rowi("ContiguousCopyTo(exact 38016) barcode", r, r == S_OK_HR ? guest_barcode(buf, 176, 176) : -9);
        fill(buf, 38016, 16);
        write_barcode(buf, 176, 88);
        row("ContiguousCopyFrom(short 38015)", hr(MfIface::Buffer2D2, b2, 9, {buf, 38015}));
        r = hr(MfIface::Buffer2D2, b2, 9, {buf, 38016});
        rowi("ContiguousCopyFrom(38016) then texture barcode", r, texture_barcode(t));
        {
            const GuestAddr out = out_ptr();
            EXPECT_EQ(mgr.buffers().create_2d(marshaler, 176, 144, 0x3231564E /*NV12*/, false, out), S_OK_HR);
            const GuestAddr dst = static_cast<GuestAddr>(rd_ptr(out));
            const GuestAddr dst2 = face(dst, MfIface::Buffer2D2, kIidIMF2DBuffer2);
            r = hr(MfIface::Buffer2D2, b22, 11, {dst2});
            const GuestAddr d2 = face(dst, MfIface::Buffer2D2, kIidIMF2DBuffer);
            auto [dl, ds, dp] = lock2d(d2);
            rowi("Copy2DTo(MFCreate2DMediaBuffer NV12) barcode", r, guest_barcode(ds, dp, 176));
            (void)hr(MfIface::Buffer2D2, d2, 4, {});
            drop(MfIface::Buffer2D2, d2);
            drop(MfIface::Buffer2D2, dst2);
            drop(MfIface::MediaBuffer, dst);
        }
        std::tie(lr, s0, pitch) = lock2d(b2);
        row("Lock2D for Lock interplay", lr);
        {
            auto [l1, lp, mx, cu] = lock1d(mb);
            rows.push_back("Lock while Lock2D held -> " + hex8(l1) + " same_pointer=" + (lp == s0 ? "1" : "0"));
            if (l1 == S_OK_HR) row("Unlock after Lock inside Lock2D", hr(MfIface::MediaBuffer, mb, 4, {}));
        }
        row("Unlock2D after interplay", hr(MfIface::Buffer2D2, b2, 4, {}));
        {
            auto [l1, lp, mx, cu] = lock1d(mb);
            row("Lock for Lock2D interplay", l1);
            auto [l2, s2, p2] = lock2d(b2);
            rows.push_back("Lock2D while Lock held -> " + hex8(l2) + " same_pointer=" + (lp == s2 ? "1" : "0"));
            if (l2 == S_OK_HR) row("Unlock2D inside Lock", hr(MfIface::Buffer2D2, b2, 4, {}));
            row("Unlock after interplay", hr(MfIface::MediaBuffer, mb, 4, {}));
        }
        {
            auto [n1, a1, p1] = lock2d(b2);
            row("nested Lock2D 1", n1);
            auto [n2, a2, p2] = lock2d(b2);
            row("nested Lock2D 2", n2);
            rows.push_back(std::string("nested Lock2D same scan0: ") + (a1 == a2 ? "1" : "0"));
        }
        row("nested Unlock2D 1", hr(MfIface::Buffer2D2, b2, 4, {}));
        row("nested Unlock2D 2", hr(MfIface::Buffer2D2, b2, 4, {}));
        row("nested Unlock2D 3 unbalanced", hr(MfIface::Buffer2D2, b2, 4, {}));
        row("Unlock unbalanced", hr(MfIface::MediaBuffer, mb, 4, {}));
        texture_fill_barcode(t, 66);
        {
            auto [rr, s, p, len] = lock2dsize(b22, kLockFlagsReadWrite);
            const int seen = rr == S_OK_HR ? guest_barcode(s, p, 176) : -9;
            if (rr == S_OK_HR) {
                write_barcode(s, p, 44);
                (void)hr(MfIface::Buffer2D2, b22, 4, {});
            }
            rows.push_back("Lock2DSize(ReadWrite) sees " + std::to_string(seen) + ", write 44 then texture barcode -> " +
                           hex8(rr) + " " + std::to_string(texture_barcode(t)));
        }
        texture_fill_barcode(t, 99);
        {
            auto [rr, s, p, len] = lock2dsize(b22, kLockFlagsWrite);
            const int seen = guest_barcode(s, p, 176);
            const u8 first = read_bytes(s, 1)[0];
            const u8 inner = read_bytes(s + p * 8 + 24, 1)[0];
            rows.push_back("Lock2DSize(Write) sees before writing -> " + hex8(rr) + " " +
                           (seen == 99 ? "texture" : (first == 0 && inner == 0 ? "zero" : "other")));
            (void)hr(MfIface::Buffer2D2, b22, 4, {});
        }
        row("SetCurrentLength(38017) above max", hr(MfIface::MediaBuffer, mb, 6, {38017}));
        row("SetCurrentLength(100) below max", hr(MfIface::MediaBuffer, mb, 6, {100}));
        fill(v, 4, 0xCC);
        rowv("GetCurrentLength after SetCurrentLength(100)", hr(MfIface::MediaBuffer, mb, 5, {v}), rd32(v));
        {
            auto [l1, lp, mx, cu] = lock1d(mb);
            rows.push_back("Lock after SetCurrentLength(100) -> " + hex8(l1) + " max=" + std::to_string(mx) +
                           " cur=" + std::to_string(cu));
            if (l1 == S_OK_HR) (void)hr(MfIface::MediaBuffer, mb, 4, {});
        }
        drop(MfIface::Buffer2D2, b2);
        drop(MfIface::Buffer2D2, b22);
    }
    {
        const u32 before = fake(t).refs;
        drop(MfIface::MediaBuffer, mb);
        (void)create_buffer(kIidID3D11Texture2D, t, 0, false, mb);
        const u32 with = fake(t).refs;
        rows.push_back("texture refcount without buffer=" + std::to_string(before) + " with buffer=" + std::to_string(with));
        drop(MfIface::MediaBuffer, mb);
        rows.push_back("texture refcount after buffer release=" + std::to_string(fake(t).refs));
    }
    t = guest_create(kBgra, 64, 64, 1, 0, kBindSrv | kBindRt, 0, h);
    {
        (void)create_buffer(kIidID3D11Texture2D, t, 0, true, mb);
        auto [l1, lp, mx, cu] = lock1d(mb);
        if (l1 == S_OK_HR) {
            fill(lp, 256 * 64, 0);
            fill(lp, 256, 0xAB);
            (void)hr(MfIface::MediaBuffer, mb, 4, {});
        }
        auto& bytes = bridge->texture(t).bytes;
        rows.push_back(std::string("bgra bottom-up Lock row 0 lands in texture row: ") +
                       (bytes[0] == 0xAB ? "first" : bytes[256 * 63] == 0xAB ? "last" : "other"));
        const GuestAddr b2 = face(mb, MfIface::Buffer2D2, kIidIMF2DBuffer);
        auto [lr, s0, pitch] = lock2d(b2);
        rows.push_back("bgra bottom-up Lock2D -> " + hex8(lr) + " pitch=" + std::to_string(pitch));
        if (lr == S_OK_HR) (void)hr(MfIface::Buffer2D2, b2, 4, {});
        drop(MfIface::Buffer2D2, b2);
        drop(MfIface::MediaBuffer, mb);
    }

    rows.push_back("== DXGI buffer P010");
    t = guest_create(kP010, 176, 144, 1, 0, kBindSrv, 0, h);
    row("CreateTexture2D P010 176x144 SHADER_RESOURCE", h);
    row("p010 MFCreateDXGISurfaceBuffer", create_buffer(kIidID3D11Texture2D, t, 0, false, mb));
    {
        const GuestAddr v = alloc(4);
        fill(v, 4, 0xCC);
        rowv("p010 GetMaxLength", hr(MfIface::MediaBuffer, mb, 7, {v}), rd32(v));
        fill(v, 4, 0xCC);
        rowv("p010 GetCurrentLength", hr(MfIface::MediaBuffer, mb, 5, {v}), rd32(v));
        const GuestAddr b2 = face(mb, MfIface::Buffer2D2, kIidIMF2DBuffer);
        const GuestAddr b22 = face(mb, MfIface::Buffer2D2, kIidIMF2DBuffer2);
        const GuestAddr c = alloc(4), ic = alloc(4);
        (void)hr(MfIface::Buffer2D2, b2, 7, {c});
        fill(ic, 4, 7);
        (void)hr(MfIface::Buffer2D2, b2, 6, {ic});
        auto [lr, s0, pitch] = lock2d(b2);
        rows.push_back("p010 Lock2D -> " + hex8(lr) + " pitch=" + std::to_string(pitch) + " contig=" + std::to_string(rd32(c)) +
                       " iscontig=" + std::to_string(rd32(ic)));
        if (lr == S_OK_HR) {
            write_barcode(s0, pitch, 201, true);
            (void)hr(MfIface::Buffer2D2, b2, 4, {});
        }
        rowi("p010 Lock2D write barcode 201 then texture barcode", lr, texture_barcode(t));
        {
            auto [rr, s, p, len] = lock2dsize(b22, kLockFlagsRead);
            if (rr == S_OK_HR) {
                write_barcode(s, p, 33, true);
                (void)hr(MfIface::Buffer2D2, b22, 4, {});
            }
            rows.push_back("p010 Lock2DSize(Read) write 33 then texture barcode -> " + hex8(rr) + " " +
                           std::to_string(texture_barcode(t)) + " len=" + std::to_string(len));
        }
        {
            auto [rr, s, p, len] = lock2dsize(b22, kLockFlagsWrite);
            if (rr == S_OK_HR) {
                write_barcode(s, p, 34, true);
                (void)hr(MfIface::Buffer2D2, b22, 4, {});
            }
            rowi("p010 Lock2DSize(Write) write 34 then texture barcode", rr, texture_barcode(t));
        }
        {
            auto [l1, lp, mx, cu] = lock1d(mb);
            if (l1 == S_OK_HR) {
                write_barcode(lp, 352, 55, true);
                (void)hr(MfIface::MediaBuffer, mb, 4, {});
            }
            rows.push_back("p010 Lock (1D) max=" + std::to_string(mx) + " cur=" + std::to_string(cu) +
                           " write 55 at pitch 352 then texture barcode -> " + hex8(l1) + " " +
                           std::to_string(texture_barcode(t)));
        }
        drop(MfIface::Buffer2D2, b2);
        drop(MfIface::Buffer2D2, b22);
        drop(MfIface::MediaBuffer, mb);
    }
    {
        GuestAddr bu = 0;
        row("p010 bottom-up MFCreateDXGISurfaceBuffer", create_buffer(kIidID3D11Texture2D, t, 0, true, bu));
    }

    rows.push_back("== DXGI buffer storage");
    t = guest_create(kNv12, 176, 144, 1, 0, kBindSrv, 0, h);
    {
        GuestAddr m1 = 0, m2 = 0;
        (void)create_buffer(kIidID3D11Texture2D, t, 0, false, m1);
        (void)create_buffer(kIidID3D11Texture2D, t, 0, false, m2);
        const GuestAddr d1 = face(m1, MfIface::DxgiBuffer, kIidIMFDXGIBuffer);
        const GuestAddr d2 = face(m2, MfIface::DxgiBuffer, kIidIMFDXGIBuffer);
        const GuestAddr a = make_fake({kIidAttributes});
        const GuestAddr key = put_guid(kKeyA);
        const usize texture_calls = fake(t).calls.size();
        row("buffer 1 SetUnknown(key)", hr(MfIface::DxgiBuffer, d1, 6, {key, a}));
        GuestAddr out = out_ptr();
        u32 r = hr(MfIface::DxgiBuffer, d2, 5, {key, put_guid(kIidAttributes), out});
        GuestAddr p = r == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(out)) : 0;
        rowt("buffer 2 GetUnknown(key)", r, r == S_OK_HR ? same(p, a) : "absent");
        if (p) --fake(p).refs;
        row("buffer 2 SetUnknown(key)", hr(MfIface::DxgiBuffer, d2, 6, {key, a}));
        // The store is the buffer's: nothing reached the texture's private
        // data (ID3D11DeviceChild SetPrivateData 5 / SetPrivateDataInterface 6),
        // so its GetPrivateData answers DXGI_ERROR_NOT_FOUND with size 0.
        bool touched = false;
        for (usize i = texture_calls; i < fake(t).calls.size(); ++i)
            touched = touched || fake(t).calls[i] == 5 || fake(t).calls[i] == 6;
        rows.push_back(std::string("texture GetPrivateData(key) size -> ") + (touched ? "00000000 16" : "887a0002 0"));
        rowv("attributes refcount held", S_OK_HR, fake(a).refs);
        drop(MfIface::DxgiBuffer, d1);
        drop(MfIface::MediaBuffer, m1);
        rowv("attributes refcount after buffer 1 release", S_OK_HR, fake(a).refs);
        drop(MfIface::DxgiBuffer, d2);
        drop(MfIface::MediaBuffer, m2);
        rowv("attributes refcount after buffer 2 release", S_OK_HR, fake(a).refs);
    }
    return rows;
}

TEST_P(MfDxgiBufferTest, ReplaysTheM4BufferSections) {
    const Recording r = Recording::load("mf_m4_dxgi_probe", is64 ? 64 : 32);
    std::vector<std::string> want;
    for (const char* s : {"DXGI buffer more", "DXGI buffer P010", "DXGI buffer storage"}) {
        want.push_back(std::string("== ") + s);
        for (const auto& l : r.section(s)) want.push_back(l);
    }
    const auto got = run_m4_sections();
    ASSERT_EQ(got.size(), want.size());
    for (usize i = 0; i < got.size(); ++i) EXPECT_EQ(got[i], want[i]) << "row " << i;
}

TEST_P(MfDxgiBufferTest, TwoThreadsLockTheSameBuffer) {
    // Two guest threads Lock2D one buffer: the nest is shared (one shadow,
    // one read at the first lock, one write-back after the last unlock), each
    // thread's rows land in the texture.
    u32 h = 0;
    const GuestAddr t = guest_create(kNv12, 176, 144, 1, 0, kBindSrv, 0, h);
    GuestAddr mb = 0;
    ASSERT_EQ(create_buffer(kIidID3D11Texture2D, t, 0, false, mb), S_OK_HR);
    const GuestAddr b2 = face(mb, MfIface::Buffer2D2, kIidIMF2DBuffer);
    auto [la, sa, pa] = lock2d(b2);
    ASSERT_EQ(la, S_OK_HR);
    std::atomic<GuestAddr> sb{0};
    std::thread other([&, x64 = is64] {
        const GuestAddr s = alloc(8), p = alloc(4);
        const u64 args[3] = {b2, s, p};
        EXPECT_EQ(call_own_cell(b2, 3, args, 3, x64), S_OK_HR);
        sb = static_cast<GuestAddr>(x64 ? rd64(s) : rd32(s));
        const u8 v = 0xB2;
        for (u32 x = 0; x < 176; ++x) (void)memory.write_bytes(sb.load() + 20 * 176 + x, &v, 1);
        const u64 un[1] = {b2};
        EXPECT_EQ(call_own_cell(b2, 4, un, 1, x64), S_OK_HR);
    });
    other.join();
    EXPECT_EQ(sb.load(), sa);  // one shadow
    const u32 writes_before = bridge->calls.write;
    const u8 v = 0xA1;
    for (u32 x = 0; x < 176; ++x) (void)memory.write_bytes(sa + 10 * 176 + x, &v, 1);
    EXPECT_EQ(bridge->calls.write, writes_before);  // nothing written back while a lock is held
    EXPECT_EQ(hr(MfIface::Buffer2D2, b2, 4, {}), S_OK_HR);
    EXPECT_EQ(bridge->calls.write, writes_before + 1);
    EXPECT_EQ(bridge->texture(t).bytes[10 * 176 + 5], 0xA1);
    EXPECT_EQ(bridge->texture(t).bytes[20 * 176 + 5], 0xB2);
    EXPECT_EQ(bridge->calls.read, 1u);
    drop(MfIface::Buffer2D2, b2);
    drop(MfIface::MediaBuffer, mb);
}

TEST_P(MfDxgiBufferTest, ReadOnlyLockNeverWritesBack) {
    u32 h = 0;
    const GuestAddr t = guest_create(kNv12, 176, 144, 1, 0, kBindSrv, 0, h);
    GuestAddr mb = 0;
    ASSERT_EQ(create_buffer(kIidID3D11Texture2D, t, 0, false, mb), S_OK_HR);
    const GuestAddr b22 = face(mb, MfIface::Buffer2D2, kIidIMF2DBuffer2);
    for (int i = 0; i < 3; ++i) {
        auto [r, s, p, len] = lock2dsize(b22, kLockFlagsRead);
        ASSERT_EQ(r, S_OK_HR);
        EXPECT_EQ(hr(MfIface::Buffer2D2, b22, 4, {}), S_OK_HR);
    }
    EXPECT_EQ(bridge->calls.write, 0u);
    EXPECT_EQ(bridge->calls.read, 3u);
    // Learn MF2DBuffer_LockFlags: only Read, Write, ReadWrite.
    auto [r, s, p, len] = lock2dsize(b22, 0);
    EXPECT_EQ(r, E_INVALIDARG_HR);
    drop(MfIface::Buffer2D2, b22);
    drop(MfIface::MediaBuffer, mb);
    EXPECT_EQ(fake(t).refs, 1u);  // the buffer's texture reference is gone
}

TEST_P(MfDxgiBufferTest, FormatMapsReplay) {
    // Every "== Format maps" row, both directions.
    const Recording r = Recording::load("mf_m4_dxgi_probe", is64 ? 64 : 32);
    const auto lines = r.section("Format maps");
    ASSERT_FALSE(lines.empty());
    const auto parse = [](const std::string& s) -> u32 {
        // A FOURCC (printable, not all digits: "420O" too) or a decimal value.
        if (s.size() == 4 && !std::all_of(s.begin(), s.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); }))
            return u32(u8(s[0])) | u32(u8(s[1])) << 8 | u32(u8(s[2])) << 16 | u32(u8(s[3])) << 24;
        if (s == "0xFFFFFFFF") return 0xFFFFFFFFu;
        return static_cast<u32>(std::stoul(s));
    };
    usize checked = 0;
    std::set<u32> dxgi_listed;
    for (const auto& l : lines) {
        const usize open = l.find('('), close = l.find("): ");
        if (open == std::string::npos || close == std::string::npos) continue;
        const std::string fn = l.substr(0, open);
        const u32 in = parse(l.substr(open + 1, close - open - 1));
        const u32 want = parse(l.substr(close + 3));
        if (fn.rfind("MFMapDX9FormatToDXGIFormat", 0) == 0) {
            EXPECT_EQ(call_dx("MFMapDX9FormatToDXGIFormat", {in}), want) << l;
        } else {
            EXPECT_EQ(call_dx("MFMapDXGIFormatToDX9Format", {in}), want) << l;
            dxgi_listed.insert(in);
        }
        ++checked;
    }
    // The recording lists only nonzero DXGI -> DX9 results for 0..132.
    for (u32 f = 0; f <= 132; ++f)
        if (!dxgi_listed.count(f)) EXPECT_EQ(call_dx("MFMapDXGIFormatToDX9Format", {f}), 0u) << f;
    EXPECT_GT(checked, 100u);
}

}  // namespace
