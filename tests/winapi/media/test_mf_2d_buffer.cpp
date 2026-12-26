// MFCreate2DMediaBuffer / IMF2DBuffer / IMF2DBuffer2 and MFCopyImage. Every
// grid row of mf_core_probe{64,32}.expected "IMF2DBuffer strides" is replayed
// through a real buffer by the probe's own procedure
// (tools/oracle_probe/mf_core_probe.c probe_2d_one), and the whole line is
// compared; the lock-state, IMF2DBuffer2 and MFCopyImage rows likewise.
#include "mf_platform_fixture.hpp"
#include "mf_oracle_replay.hpp"

#include <cstdio>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

enum : u32 { Lock = 3, Unlock = 4, GetCurrentLength = 5, GetMaxLength = 7 };
enum : u32 { Lock2D = 3, Unlock2D = 4, GetScanline0AndPitch = 5, IsContiguousFormat = 6,
             GetContiguousLength = 7, ContiguousCopyTo = 8, ContiguousCopyFrom = 9,
             Lock2DSize = 10, Copy2DTo = 11 };

constexpr u32 MF_E_INVALIDMEDIATYPE_HR = 0xC00D36B4u;

u32 fourcc_of(const std::string& name) {
    static const std::map<std::string, u32> k = {
        {"NV12", kFourccNV12}, {"YV12", kFourccYV12}, {"IYUV", kFourccIYUV}, {"I420", kFourccI420},
        {"YUY2", kFourccYUY2}, {"UYVY", kFourccUYVY}, {"P010", kFourccP010},
        {"RGB32", kD3dfmtX8R8G8B8}, {"ARGB32", kD3dfmtA8R8G8B8}, {"RGB24", kD3dfmtR8G8B8},
        {"RGB565", kD3dfmtR5G6B5}, {"RGB555", kD3dfmtX1R5G5B5}, {"L8", kD3dfmtL8}, {"D16", kD3dfmtD16},
        {"base-tag-0", 0},
    };
    return k.at(name);
}

std::string hex8(u32 v) {
    char b[16];
    std::snprintf(b, sizeof b, "%08x", v);
    return b;
}

class Mf2DTest : public MfPlatformFixture {
protected:
    Recording rec() const { return Recording::load("mf_core_probe", is64 ? 64 : 32); }

    GuestAddr make_2d(u32 w, u32 h, u32 fourcc, bool bu, u32* hr_out = nullptr) {
        const GuestAddr out = out_ptr();
        const u32 h_ = mgr.buffers().create_2d(marshaler, w, h, fourcc, bu, out);
        if (hr_out) *hr_out = h_;
        return h_ == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(out)) : 0;
    }
    GuestAddr as_2d(GuestAddr mb) {
        auto [h, p] = qi(MfIface::MediaBuffer, mb, MfObjectTable::iid(MfIface::Buffer2D));
        EXPECT_EQ(h, S_OK_HR);
        return p;
    }
    std::pair<u32, u32> out32(MfIface i, GuestAddr self, u32 slot) {
        const GuestAddr p = alloc(4);
        fill(p, 4, 0xCC);
        const u32 h = hr(i, self, slot, {p});
        return {h, rd32(p)};
    }
    std::tuple<u32, GuestAddr, i32> lock2d(GuestAddr b2) {
        const GuestAddr ps = out_ptr(), pp = alloc(4);
        const u32 h = hr(MfIface::Buffer2D2, b2, Lock2D, {ps, pp});
        return {h, static_cast<GuestAddr>(rd_ptr(ps)), static_cast<i32>(rd32(pp))};
    }
    void write_barcode(GuestAddr y, i32 pitch, int value) {
    for (int i = 0; i < 8; ++i)
        for (int r = 0; r < 16; ++r)
            for (int c = 0; c < 16; ++c)
                (void)memory.write_u8(y + static_cast<i64>(r) * pitch + 16 + 16 * i + c,
                                      (value >> i) & 1 ? 235 : 16);
}
    int read_barcode(GuestAddr y, i32 pitch, u32 width) {
    if (width < 144) return -1;
    int v = 0;
    for (int i = 0; i < 8; ++i) {
        unsigned sum = 0;
        for (int r = 4; r < 12; ++r)
            for (int c = 0; c < 8; ++c) sum += memory.read_u8(y + static_cast<i64>(r) * pitch + 16 + 16 * i + 4 + c).value();
        sum /= 64;
        if (sum > 160) v |= 1 << i;
        else if (sum >= 96) return -1;
    }
    return v;
}

    u8 b(GuestAddr a) { return memory.read_u8(a).value(); }
    void set(GuestAddr a, u8 v) { ASSERT_TRUE(memory.write_u8(a, v).is_ok()); }

    /// mf_core_probe.c probe_2d_one, on our buffer.
    std::string replay_one(const std::string& sub, u32 w, u32 h, bool bu) {
        std::string head = "2d " + sub + " " + std::to_string(w) + "x" + std::to_string(h) +
                           " bu=" + (bu ? "1" : "0") + " -> ";
        u32 created = 0;
        const GuestAddr mb = make_2d(w, h, fourcc_of(sub), bu, &created);
        if (created != S_OK_HR) return head + hex8(created);
        const GuestAddr b2 = as_2d(mb);
        const u32 max = out32(MfIface::MediaBuffer, mb, GetMaxLength).second;
        const auto [hc, contig] = out32(MfIface::Buffer2D2, b2, GetContiguousLength);
        const auto [hi, is_contig] = out32(MfIface::Buffer2D2, b2, IsContiguousFormat);
        auto [hl, scan0, pitch] = lock2d(b2);
        std::string rel = "nolock", cc = "-", first = "-", wb = "-", vis = "-";
        if (hl == S_OK_HR) {
            const bool one_row = h == 1;
            const i64 apitch = pitch < 0 ? -static_cast<i64>(pitch) : pitch;
            const GuestAddr s0 = scan0;
            const GuestAddr lo = scan0 + (pitch < 0 ? static_cast<i64>(pitch) * (h - 1) : 0);
            const GuestAddr hi_end = lo + apitch * h;
            const GuestAddr copy = mgr.services().heap_alloc(contig ? contig : 1, 16);
            std::vector<u8> zero(static_cast<usize>(apitch), 0);
            for (u32 r = 0; r < h; ++r)
                EXPECT_TRUE(memory.write_bytes(scan0 + static_cast<i64>(pitch) * r, zero.data(), zero.size()).is_ok());
            const u8 top_m = 0x5A, bot_m = 0xA5;
            set(scan0, top_m);
            if (!one_row) set(scan0 + static_cast<i64>(pitch) * (h - 1), bot_m);
            EXPECT_EQ(hr(MfIface::Buffer2D2, b2, Unlock2D), S_OK_HR);
            int top_first = -1;
            i64 cstride = -1;
            u32 pos_other = 0;
            if (contig && hr(MfIface::Buffer2D2, b2, ContiguousCopyTo, {copy, contig}) == S_OK_HR) {
                std::vector<u8> c = read_bytes(copy, contig);
                top_first = c[0] == top_m ? 1 : c[0] == bot_m ? 0 : -1;
                const u8 other = top_first == 1 ? bot_m : top_m;
                if (!one_row && top_first >= 0)
                    for (u32 k = 1; k < contig; ++k)
                        if (c[k] == other) { pos_other = k; cstride = static_cast<i64>(k) / (h - 1); break; }
                const char* tf = top_first ? "top-first" : "bottom-first";
                if (top_first < 0) cc = "other";
                else if (one_row) cc = "top-first";
                else if (cstride < 0) cc = std::string(tf) + ":nosecond";
                else if (cstride * (h - 1) != static_cast<i64>(pos_other)) cc = std::string(tf) + ":at" + std::to_string(pos_other);
                else cc = std::string(tf) + ":" + std::to_string(cstride);
            }
            const GuestAddr pbase = out_ptr();
            if (hr(MfIface::MediaBuffer, mb, Lock, {pbase, 0, 0}) == S_OK_HR) {
                const GuestAddr base = static_cast<GuestAddr>(rd_ptr(pbase));
                const u8 v = b(base);
                first = one_row ? (v == top_m ? "top" : "other") : v == top_m ? "top" : v == bot_m ? "bottom" : "other";
                if (base == s0) rel = "same";
                else if (base >= lo && base < hi_end)
                    rel = "inside:" + std::to_string(static_cast<i64>(base - s0)) + "/" + std::to_string(static_cast<i64>(base - lo));
                else rel = "foreign";
                set(base, 0x3C);
                if (top_first >= 0 && contig && hr(MfIface::Buffer2D2, b2, ContiguousCopyTo, {copy, contig}) == S_OK_HR) {
                    const bool at0 = b(copy) == 0x3C;
                    const bool atn = !one_row && pos_other > 0 && b(copy + pos_other) == 0x3C;
                    vis = at0 ? (top_first ? "top" : "bottom") : atn ? (top_first ? "bottom" : "top") : "none";
                } else {
                    vis = "unknown";
                }
                EXPECT_EQ(hr(MfIface::MediaBuffer, mb, Unlock), S_OK_HR);
                auto [h2, s2, p2] = lock2d(b2);
                if (h2 == S_OK_HR) {
                    const GuestAddr l2 = s2 + static_cast<i64>(p2) * (h - 1);
                    wb = b(s2) == 0x3C ? "top" : (!one_row && b(l2) == 0x3C) ? "bottom" : "none";
                    EXPECT_EQ(hr(MfIface::Buffer2D2, b2, Unlock2D), S_OK_HR);
                }
            }
            mgr.services().heap_free(copy);
        }
        EXPECT_EQ(release(MfIface::Buffer2D2, b2), 1u);
        EXPECT_EQ(release(MfIface::MediaBuffer, mb), 0u);
        return head + hex8(created) + " lock2d=" + hex8(hl) + " pitch=" + std::to_string(pitch) +
               " contig=" + hex8(hc) + ":" + std::to_string(contig) + " iscontig=" + hex8(hi) + ":" +
               std::to_string(is_contig) + " max=" + std::to_string(max) + " cc=" + cc + " lock=" + rel +
               " first=" + first + " vis=" + vis + " wb=" + wb;
    }
};

TEST_P(Mf2DTest, Every2DGridRowMatches) {
    const Recording r = rec();
    usize n = 0;
    for (const std::string& line : r.section("IMF2DBuffer strides")) {
        if (line.rfind("2d ", 0) != 0 || line.rfind("2d buffer", 0) == 0) continue;
        char sub[32] = {};
        unsigned w = 0, h = 0, bu = 0;
        ASSERT_EQ(std::sscanf(line.c_str(), "2d %31s %ux%u bu=%u", sub, &w, &h, &bu), 4) << line;
        EXPECT_EQ(replay_one(sub, w, h, bu != 0), line);
        ++n;
    }
    EXPECT_EQ(n, 14u * 13u * 5u * 2u + 1u);  // the probe's grid plus FourCC 0
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
    EXPECT_TRUE(heap_live.empty());
}

TEST_P(Mf2DTest, GeometryMatchesTheBufferItBuilds) {
    // The pure rule and a real buffer agree (pitch, lengths, scan0).
    for (bool bu : {false, true}) {
        Mf2DResult g = mf_2d_geometry(kD3dfmtX8R8G8B8, 176, 144, bu);
        ASSERT_EQ(g.hr, S_OK_HR);
        const GuestAddr mb = make_2d(176, 144, kD3dfmtX8R8G8B8, bu);
        const GuestAddr b2 = as_2d(mb);
        auto [h, s0, pitch] = lock2d(b2);
        ASSERT_EQ(h, S_OK_HR);
        EXPECT_EQ(pitch, g.geometry.pitch);
        auto e = mgr.table().find_as<MfBuffer2D>(mb);
        ASSERT_TRUE(e);
        EXPECT_EQ(s0, e->base() + g.geometry.scan0_offset);
        EXPECT_EQ(hr(MfIface::Buffer2D2, b2, Unlock2D), S_OK_HR);
        (void)release(MfIface::Buffer2D2, b2);
        EXPECT_EQ(release(MfIface::MediaBuffer, mb), 0u);
    }
}

TEST_P(Mf2DTest, HugeSurfaceMatchesRecording) {
    // mf_m1_addenda_probe "huge ...": Windows creates a surface past 32 bits
    // with wrapped DWORD lengths; Lock2D works, Lock() reports the
    // arithmetic overflow and SetCurrentLength(100) exceeds the wrapped max.
    const Recording r = Recording::load("mf_m1_addenda_probe", is64 ? 64 : 32);
    for (const auto& [name, w, hh] : {std::tuple{"RGB32 65536x65536", 0x10000u, 0x10000u},
                                      std::tuple{"RGB32 65536x32768", 0x10000u, 0x8000u}}) {
        u32 created = 0;
        const GuestAddr mb = make_2d(w, hh, kD3dfmtX8R8G8B8, false, &created);
        const std::string head = std::string("huge ") + name + " -> " + hex8(created);
        ASSERT_EQ(created, S_OK_HR) << name;
        const GuestAddr b2 = as_2d(mb);
        const auto [hm, max] = out32(MfIface::MediaBuffer, mb, GetMaxLength);
        const auto [hc0, cur] = out32(MfIface::MediaBuffer, mb, GetCurrentLength);
        const auto [hc, contig] = out32(MfIface::Buffer2D2, b2, GetContiguousLength);
        auto [hl2, s0, pitch] = lock2d(b2);
        if (hl2 == S_OK_HR) EXPECT_EQ(hr(MfIface::Buffer2D2, b2, Unlock2D), S_OK_HR);
        const GuestAddr pp = out_ptr(), pmax = alloc(4), pcur = alloc(4);
        const u32 hl = hr(MfIface::MediaBuffer, mb, Lock, {pp, pmax, pcur});
        if (hl == S_OK_HR) EXPECT_EQ(hr(MfIface::MediaBuffer, mb, Unlock), S_OK_HR);
        const u32 hs = hr(MfIface::MediaBuffer, mb, 6, {100});
        (void)hc0;
        const std::string got = head + " maxhr=" + hex8(hm) + " max=" + std::to_string(max) + " cur=" + std::to_string(cur) +
                                " contighr=" + hex8(hc) + " contig=" + std::to_string(contig) + " lock2d=" + hex8(hl2) +
                                " pitch=" + std::to_string(hl2 == S_OK_HR ? pitch : 0) + " lock=" + hex8(hl) +
                                " lmax=" + std::to_string(hl == S_OK_HR ? rd32(pmax) : 0) +
                                " lcur=" + std::to_string(hl == S_OK_HR ? rd32(pcur) : 0) + " setcur=" + hex8(hs);
        EXPECT_EQ(got, r.find(std::string("huge ") + name)->line);
        (void)release(MfIface::Buffer2D2, b2);
        EXPECT_EQ(release(MfIface::MediaBuffer, mb), 0u);
    }
    // The 1 GiB / 1.5 GiB surfaces: their geometry and Lock2D as recorded
    // (the storage is the heap's; a test heap cannot hold it, so a lazily
    // committed address stands in, as MfPlatServices::heap_alloc allows).
    auto real_alloc = mgr.services().heap_alloc;
    mgr.services().heap_alloc = [&](u64 size, u32 align) -> GuestAddr {
        return size > HEAP_SIZE ? GuestAddr{0x80000000u} : real_alloc(size, align);
    };
    auto real_free = mgr.services().heap_free;
    mgr.services().heap_free = [&](GuestAddr p) { if (p != 0x80000000u) real_free(p); };
    for (const auto& [name, w, hh, f] : {std::tuple{"NV12 32768x32768", 0x8000u, 0x8000u, kFourccNV12},
                                         std::tuple{"RGB32 16384x16384", 0x4000u, 0x4000u, kD3dfmtX8R8G8B8}}) {
        const std::string line = r.find(std::string("huge ") + name)->line;
        u32 created = 0;
        const GuestAddr mb = make_2d(w, hh, f, false, &created);
        ASSERT_EQ(created, S_OK_HR) << name;
        const GuestAddr b2 = as_2d(mb);
        EXPECT_EQ("max=" + std::to_string(out32(MfIface::MediaBuffer, mb, GetMaxLength).second), "max=" + word(line, "max"));
        EXPECT_EQ(std::to_string(out32(MfIface::Buffer2D2, b2, GetContiguousLength).second), word(line, "contig"));
        auto [hl2, s0, pitch] = lock2d(b2);
        EXPECT_EQ(hex8(hl2), word(line, "lock2d"));
        EXPECT_EQ(std::to_string(pitch), word(line, "pitch"));
        if (hl2 == S_OK_HR) EXPECT_EQ(hr(MfIface::Buffer2D2, b2, Unlock2D), S_OK_HR);
        (void)release(MfIface::Buffer2D2, b2);
        EXPECT_EQ(release(MfIface::MediaBuffer, mb), 0u);
    }
    mgr.services().heap_alloc = real_alloc;
    mgr.services().heap_free = real_free;
    EXPECT_TRUE(heap_live.empty());
}

TEST_P(Mf2DTest, LockOutputsMatchRecording) {
    const Recording r = Recording::load("mf_platform_probe", is64 ? 64 : 32);
    const GuestAddr mb = make_2d(176, 144, kFourccNV12, false);
    const GuestAddr pp = out_ptr(), pm = alloc(4), pc = alloc(4);
    ASSERT_EQ(hr(MfIface::MediaBuffer, mb, Lock, {pp, pm, pc}), S_OK_HR);
    EXPECT_EQ("max=" + std::to_string(rd32(pm)) + " cur=" + std::to_string(rd32(pc)),
              r.fact("2D NV12 176x144 Lock outputs: "));
    EXPECT_EQ(hr(MfIface::MediaBuffer, mb, Unlock), S_OK_HR);
    EXPECT_EQ(hr(MfIface::MediaBuffer, mb, 6, {41472}), r.row("2D SetCurrentLength(max)").hr);
    EXPECT_EQ(hr(MfIface::MediaBuffer, mb, 6, {41473}), r.row("2D SetCurrentLength(max+1)").hr);
    EXPECT_EQ(release(MfIface::MediaBuffer, mb), 0u);
}

TEST_P(Mf2DTest, LockStateMatchesRecording) {
    const Recording r = rec();
    const GuestAddr mb = make_2d(176, 144, kFourccNV12, false);
    const GuestAddr b2 = as_2d(mb);
    EXPECT_EQ(std::to_string(out32(MfIface::MediaBuffer, mb, GetCurrentLength).second),
              r.row("NV12 176x144 GetCurrentLength initial").rest);
    GuestAddr ps = out_ptr(), pp = alloc(4);
    Row row = r.row("GetScanline0AndPitch unlocked");
    EXPECT_EQ(hr(MfIface::Buffer2D2, b2, GetScanline0AndPitch, {ps, pp}), row.hr);
    EXPECT_EQ(row.rest, untouched_ptr(ps) ? "untouched" : rd_ptr(ps) == 0 ? "null" : "set");
    auto [hl, p, pitch] = lock2d(b2);
    ASSERT_EQ(hl, S_OK_HR);
    ps = out_ptr();
    EXPECT_EQ(hr(MfIface::Buffer2D2, b2, GetScanline0AndPitch, {ps, pp}), r.row("GetScanline0AndPitch locked").hr);
    EXPECT_EQ(std::string("scan0=") + (rd_ptr(ps) == p ? "same" : "other") + " pitch=" +
                  std::to_string(static_cast<i32>(rd32(pp))),
              r.row("GetScanline0AndPitch locked").rest);
    EXPECT_EQ(hr(MfIface::MediaBuffer, mb, Lock, {out_ptr(), 0, 0}), r.row("Lock while Lock2D held").hr);
    auto [hn, q, pq] = lock2d(b2);
    EXPECT_EQ(hn, r.row("Lock2D nested").hr);
    EXPECT_EQ(q == p ? "same" : "other", r.row("Lock2D nested").rest);
    EXPECT_EQ(hr(MfIface::Buffer2D2, b2, Unlock2D), S_OK_HR);
    EXPECT_EQ(hr(MfIface::Buffer2D2, b2, Unlock2D), r.row("Unlock2D").hr);
    EXPECT_EQ(hr(MfIface::Buffer2D2, b2, Unlock2D), r.row("Unlock2D unbalanced").hr);
    EXPECT_EQ(hr(MfIface::MediaBuffer, mb, Lock, {out_ptr(), 0, 0}), S_OK_HR);
    EXPECT_EQ(std::get<0>(lock2d(b2)), r.row("Lock2D while Lock held").hr);
    EXPECT_EQ(hr(MfIface::MediaBuffer, mb, Unlock), S_OK_HR);
    EXPECT_EQ(std::to_string(out32(MfIface::MediaBuffer, mb, GetCurrentLength).second),
              r.row("GetCurrentLength after Lock/Unlock").rest);
    (void)pitch; (void)pq;
    (void)release(MfIface::Buffer2D2, b2);
    EXPECT_EQ(release(MfIface::MediaBuffer, mb), 0u);
}

TEST_P(Mf2DTest, ContiguousCopiesMatchRecording) {
    const Recording r = rec();
    const GuestAddr mb = make_2d(176, 144, kFourccNV12, false);
    const GuestAddr b2 = as_2d(mb);
    const u32 len = out32(MfIface::Buffer2D2, b2, GetContiguousLength).second;
    const GuestAddr dst = alloc(len + 16), src = alloc(len + 16);
    fill(src, len + 16, 0);
    EXPECT_EQ(hr(MfIface::Buffer2D2, b2, ContiguousCopyTo, {dst, len - 1}), r.row("ContiguousCopyTo short").hr);
    EXPECT_EQ(hr(MfIface::Buffer2D2, b2, ContiguousCopyTo, {dst, len}), r.row("ContiguousCopyTo exact").hr);
    EXPECT_EQ(hr(MfIface::Buffer2D2, b2, ContiguousCopyTo, {dst, len + 16}), r.row("ContiguousCopyTo larger").hr);
    EXPECT_EQ(hr(MfIface::Buffer2D2, b2, ContiguousCopyFrom, {src, len - 1}), r.row("ContiguousCopyFrom short").hr);
    write_barcode(src, 176, 77);
    EXPECT_EQ(hr(MfIface::Buffer2D2, b2, ContiguousCopyFrom, {src, len}), r.row("ContiguousCopyFrom exact").hr);
    auto [hl, p, pitch] = lock2d(b2);
    ASSERT_EQ(hl, S_OK_HR);
    EXPECT_EQ(std::to_string(read_barcode(p, pitch, 176)), r.row("barcode after ContiguousCopyFrom").rest);
    EXPECT_EQ(hr(MfIface::Buffer2D2, b2, Unlock2D), S_OK_HR);
    EXPECT_EQ(std::to_string(out32(MfIface::MediaBuffer, mb, GetCurrentLength).second),
              r.row("GetCurrentLength after ContiguousCopyFrom").rest);
    for (const auto& [name, iid] : {std::pair{"IID_IMF2DBuffer2", MfObjectTable::iid(MfIface::Buffer2D2)},
                                    std::pair{"IID_IMFDXGIBuffer", mf_guid(0xe7174cfa, 0x1c9e, 0x48b1, 0x88, 0x66, 0x62, 0x62, 0x26, 0xbf, 0xc2, 0x58)},
                                    std::pair{"IID_IMFAttributes", MfObjectTable::iid(MfIface::Attributes)}}) {
        auto [h, q] = qi(MfIface::MediaBuffer, mb, iid);
        EXPECT_EQ(h, r.row(std::string("2d buffer QI ") + name).hr) << name;
        if (h == S_OK_HR) {
            EXPECT_EQ(q, b2);  // IMF2DBuffer and IMF2DBuffer2 share one cell
            (void)release(MfIface::Buffer2D2, q);
        }
    }
    (void)release(MfIface::Buffer2D2, b2);
    EXPECT_EQ(release(MfIface::MediaBuffer, mb), 0u);
}

TEST_P(Mf2DTest, Lock2DSizeAndCopy2DToMatchRecording) {
    const Recording r = rec();
    const GuestAddr mb = make_2d(176, 144, kFourccNV12, false);
    auto [hq, b] = qi(MfIface::MediaBuffer, mb, MfObjectTable::iid(MfIface::Buffer2D2));
    EXPECT_EQ(hq, r.row("QI IMF2DBuffer2").hr);
    const std::pair<const char*, u32> flags[] = {
        {"MF2DBuffer_LockFlags_Read", 1}, {"MF2DBuffer_LockFlags_Write", 2},
        {"MF2DBuffer_LockFlags_ReadWrite", 3}, {"MF2DBuffer_LockFlags_LockTypeMask", 3},
        {"0", 0}, {"0x10", 0x10}};  // mfobjects.h MF2DBuffer_LockFlags values
    for (const auto& [name, f] : flags) {
        const GuestAddr ps = out_ptr(), pp = alloc(4), pst = out_ptr(), pl = alloc(4);
        const u32 h = hr(MfIface::Buffer2D2, b, Lock2DSize, {f, ps, pp, pst, pl});
        const Row row = r.row(std::string("Lock2DSize(") + name + ")");
        EXPECT_EQ(h, row.hr) << name;
        EXPECT_EQ("pitch=" + std::to_string(static_cast<i32>(rd32(pp))) + " len=" + std::to_string(rd32(pl)) +
                      " start=" + (rd_ptr(pst) == rd_ptr(ps) ? "scan0" : "other"),
                  row.rest) << name;
        if (h == S_OK_HR) EXPECT_EQ(hr(MfIface::Buffer2D2, b, Unlock2D), S_OK_HR);
    }
    EXPECT_EQ(std::get<0>(lock2d(b)), r.row("Lock2D then Lock2DSize: Lock2D").hr);
    {
        const GuestAddr ps = out_ptr(), pp = alloc(4), pst = out_ptr(), pl = alloc(4);
        EXPECT_EQ(hr(MfIface::Buffer2D2, b, Lock2DSize, {1, ps, pp, pst, pl}), r.row("Lock2D then Lock2DSize(Read)").hr);
    }
    EXPECT_EQ(hr(MfIface::Buffer2D2, b, Unlock2D), r.row("Unlock2D 1").hr);
    EXPECT_EQ(hr(MfIface::Buffer2D2, b, Unlock2D), r.row("Unlock2D 2").hr);
    EXPECT_EQ(hr(MfIface::Buffer2D2, b, Unlock2D), r.row("Unlock2D 3").hr);
    {
        const GuestAddr ps = out_ptr(), pp = alloc(4), pst = out_ptr(), pl = alloc(4);
        ASSERT_EQ(hr(MfIface::Buffer2D2, b, Lock2DSize, {2, ps, pp, pst, pl}), S_OK_HR);
        write_barcode(static_cast<GuestAddr>(rd_ptr(ps)), static_cast<i32>(rd32(pp)), 99);
        EXPECT_EQ(hr(MfIface::Buffer2D2, b, Unlock2D), S_OK_HR);
    }
    const GuestAddr same = make_2d(176, 144, kFourccNV12, false);
    const GuestAddr diff = make_2d(320, 240, kFourccNV12, false);
    const GuestAddr ds = qi(MfIface::MediaBuffer, same, MfObjectTable::iid(MfIface::Buffer2D2)).second;
    const GuestAddr dd = qi(MfIface::MediaBuffer, diff, MfObjectTable::iid(MfIface::Buffer2D2)).second;
    EXPECT_EQ(hr(MfIface::Buffer2D2, b, Copy2DTo, {ds}), r.row("Copy2DTo same size").hr);
    auto [hl, p, pitch] = lock2d(ds);
    EXPECT_EQ(std::to_string(read_barcode(p, pitch, 176)), r.row("Copy2DTo same size barcode").rest);
    EXPECT_EQ(hr(MfIface::Buffer2D2, ds, Unlock2D), S_OK_HR);
    EXPECT_EQ(hr(MfIface::Buffer2D2, b, Copy2DTo, {dd}), r.row("Copy2DTo different size").hr);
    EXPECT_EQ(hr(MfIface::Buffer2D2, b, Copy2DTo, {0}), r.row("Copy2DTo NULL").hr);
    EXPECT_FALSE(pending_av());
    const GuestAddr one = out_ptr();
    ASSERT_EQ(mgr.buffers().create_memory(marshaler, 176 * 144 * 3 / 2, one), S_OK_HR);
    EXPECT_EQ(qi(MfIface::MediaBuffer, static_cast<GuestAddr>(rd_ptr(one)), MfObjectTable::iid(MfIface::Buffer2D2)).first,
              r.row("1D buffer QI IMF2DBuffer2 (Copy2DTo target)").hr);
    (void)hl;
    for (GuestAddr c : {ds, dd, b}) (void)release(MfIface::Buffer2D2, c);
    for (GuestAddr c : {same, diff, mb, static_cast<GuestAddr>(rd_ptr(one))})
        EXPECT_EQ(release(MfIface::MediaBuffer, c), 0u);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(Mf2DTest, CopyImageEveryRowMatches) {
    const Recording r = rec();
    const GuestAddr src = alloc(176 * 32), dst = alloc(256 * 32);
    fill(src, 176 * 32, 0);
    fill(dst, 256 * 32, 0);
    write_barcode(src, 176, 165);
    auto& bufs = mgr.buffers();
    EXPECT_EQ(bufs.copy_image(marshaler, dst, 256, src, 176, 176, 32), r.row("MFCopyImage plain barcode").hr);
    EXPECT_EQ(std::to_string(read_barcode(dst, 256, 176)), r.row("MFCopyImage plain barcode").rest);
    fill(dst, 256 * 32, 0);
    EXPECT_EQ(bufs.copy_image(marshaler, dst, 256, src + 176 * 31, -176, 176, 32), S_OK_HR);
    EXPECT_EQ(std::to_string(read_barcode(dst, 256, 176)), r.row("MFCopyImage negative src pitch top barcode").rest);
    EXPECT_EQ(std::to_string(read_barcode(dst + 256 * 16, 256, 176)),
              r.row("MFCopyImage negative src pitch bottom barcode").rest);
    fill(dst, 256 * 32, 0x55);
    EXPECT_EQ(bufs.copy_image(marshaler, dst, 256, src, 176, 176, 0), r.row("MFCopyImage zero lines dst untouched").hr);
    EXPECT_EQ(b(dst) == 0x55 && b(dst + 256 * 31) == 0x55 ? "1" : "0", r.row("MFCopyImage zero lines dst untouched").rest);
    EXPECT_EQ(bufs.copy_image(marshaler, dst, 256, src, 176, 0, 32), r.row("MFCopyImage zero width dst untouched").hr);
    EXPECT_EQ(b(dst) == 0x55 ? "1" : "0", r.row("MFCopyImage zero width dst untouched").rest);
    EXPECT_EQ(bufs.copy_image(marshaler, dst, 128, src, 176, 176, 2), r.row("MFCopyImage width exceeds dst pitch").hr);
    EXPECT_EQ(b(dst + 128) == b(src + 128) ? "1" : "0", r.row("MFCopyImage width exceeds dst pitch").rest);
}

INSTANTIATE_TEST_SUITE_P(, Mf2DTest, ::testing::Bool(), bits_name);

// ---- pure size helpers (both bitnesses record the same values) -------------

class MfImageLayout : public ::testing::TestWithParam<int> {};

TEST_P(MfImageLayout, EverySizeRowMatches) {
    const Recording r = Recording::load("mf_core_probe", GetParam());
    usize n = 0;
    for (const std::string& line : r.section("Image size helpers")) {
        char sub[32] = {};
        unsigned w = 0, h = 0;
        if (std::sscanf(line.c_str(), "size %31s %ux%u", sub, &w, &h) != 3) continue;
        const u32 f = fourcc_of(sub);
        u32 img = 0xCCCCCCCCu, plane = 0xCCCCCCCCu;
        i32 stride = static_cast<i32>(0xCCCCCCCCu);
        const u32 hc = mf_calculate_image_size(true, f, w, h, &img);
        const u32 hp = mf_get_plane_size(f, w, h, &plane);
        const u32 hs = mf_get_stride_for_bitmap_info_header(f, w, &stride);
        const std::string got = "size " + std::string(sub) + " " + std::to_string(w) + "x" + std::to_string(h) +
                                " -> " + hex8(hc) + " image=" + std::to_string(img) + " plane=" + hex8(hp) + ":" +
                                std::to_string(plane) + " stride=" + hex8(hs) + ":" + std::to_string(stride);
        EXPECT_EQ(got, line);
        ++n;
    }
    EXPECT_EQ(n, 14u * 13u * 5u);
    u32 v = 0xCC;
    Row row = r.row("MFCalculateImageSize unknown fourcc");
    EXPECT_EQ(mf_calculate_image_size(true, 0x5A5A5A5Au, 64, 64, &v), row.hr);
    EXPECT_EQ(std::to_string(v), row.rest);
    row = r.row("MFGetPlaneSize unknown fourcc");
    EXPECT_EQ(mf_get_plane_size(0x5A5A5A5Au, 64, 64, &v), row.hr);
    EXPECT_EQ(std::to_string(v), row.rest);
    i32 s = 7;
    row = r.row("MFGetStrideForBitmapInfoHeader unknown fourcc");
    EXPECT_EQ(mf_get_stride_for_bitmap_info_header(0x5A5A5A5Au, 64, &s), row.hr);
    EXPECT_EQ(std::to_string(s), row.rest);
    // MFAudioFormat_PCM shares the base GUID tail (FourCC 1, mfapi.h):
    // not a video subtype.
    row = r.row("MFCalculateImageSize MFAudioFormat_PCM");
    EXPECT_EQ(mf_calculate_image_size(true, 1, 64, 64, &v), row.hr);
    EXPECT_EQ(std::to_string(v), row.rest);
}

TEST_P(MfImageLayout, OverflowAndExtraFormatsMatchRecording) {
    const Recording r = Recording::load("mf_platform_probe", GetParam());
    u32 v = 0xCCCCCCCCu;
    Row row = r.row("MFCalculateImageSize RGB32 65536x65536");
    EXPECT_EQ(mf_calculate_image_size(true, kD3dfmtX8R8G8B8, 0x10000, 0x10000, &v), row.hr);
    EXPECT_EQ(std::to_string(v), row.rest);
    v = 0xCCCCCCCCu;
    row = r.row("MFGetPlaneSize RGB32 65536x65536");
    EXPECT_EQ(mf_get_plane_size(kD3dfmtX8R8G8B8, 0x10000, 0x10000, &v), row.hr);
    EXPECT_EQ(std::to_string(v), row.rest);
    i32 s = 7;
    row = r.row("MFGetStrideForBitmapInfoHeader RGB32 width 2^30");
    EXPECT_EQ(mf_get_stride_for_bitmap_info_header(kD3dfmtX8R8G8B8, 0x40000000u, &s), row.hr);
    EXPECT_EQ(std::to_string(s), row.rest);
    for (const auto& [name, f] : {std::pair{"AYUV", kFourccAYUV}, std::pair{"Y210", kFourccY210},
                                  std::pair{"A2R10G10B10", kD3dfmtA2B10G10R10}, std::pair{"H264", 0x34363248u}}) {
        v = 0xCCCCCCCCu;
        row = r.row(std::string("MFCalculateImageSize ") + name + " 64x64");
        EXPECT_EQ(mf_calculate_image_size(true, f, 64, 64, &v), row.hr) << name;
        EXPECT_EQ(std::to_string(v), row.rest) << name;
    }
    EXPECT_EQ(mf_2d_geometry(kD3dfmtX8R8G8B8, 0, 0, false).hr, r.row("MFCreate2DMediaBuffer RGB32 0x0").hr);
}

INSTANTIATE_TEST_SUITE_P(, MfImageLayout, ::testing::Values(64, 32),
                         [](const ::testing::TestParamInfo<int>& i) { return i.param == 64 ? std::string("x64") : std::string("x86"); });

} // namespace
