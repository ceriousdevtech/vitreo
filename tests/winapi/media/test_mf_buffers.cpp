// System-memory, aligned, wrapper and DMO (IMediaBuffer) media buffers. Every
// expected value is a row of the winoracle recording
// mf_core_probe{64,32}.expected (tools/oracle_probe/mf_core_probe.c) or a
// Learn rule named at the assertion.
#include "mf_platform_fixture.hpp"
#include "mf_oracle_replay.hpp"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

// IMFMediaBuffer / IMediaBuffer slots (SDK C vtables).
enum : u32 { Lock = 3, Unlock = 4, GetCurrentLength = 5, SetCurrentLength = 6, GetMaxLength = 7 };
enum : u32 { LbSetLength = 3, LbGetMaxLength = 4, LbGetBufferAndLength = 5 };

// IMFDXGIBuffer (mfobjects.h MIDL_INTERFACE).
constexpr MfGuid IID_IMFDXGIBuffer =
    mf_guid(0xe7174cfa, 0x1c9e, 0x48b1, 0x88, 0x66, 0x62, 0x62, 0x26, 0xbf, 0xc2, 0x58);

class MfBuffersTest : public MfPlatformFixture {
protected:
    Recording rec() const { return Recording::load("mf_core_probe", is64 ? 64 : 32); }

    GuestAddr make_memory(u32 max, u32* hr_out = nullptr) {
        const GuestAddr out = out_ptr();
        const u32 h = mgr.buffers().create_memory(marshaler, max, out);
        if (hr_out) *hr_out = h;
        return h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(out)) : 0;
    }
    u32 get_u32(MfIface i, GuestAddr self, u32 slot, u32& v) {
        const GuestAddr p = alloc(4);
        fill(p, 4, 0xCC);
        const u32 h = hr(i, self, slot, {p});
        v = rd32(p);
        return h;
    }
    u32 cur_of(GuestAddr b) { u32 v = 0; EXPECT_EQ(get_u32(MfIface::MediaBuffer, b, GetCurrentLength, v), S_OK_HR); return v; }
    u32 max_of(GuestAddr b) { u32 v = 0; EXPECT_EQ(get_u32(MfIface::MediaBuffer, b, GetMaxLength, v), S_OK_HR); return v; }
    GuestAddr lock(GuestAddr b, u32* max = nullptr, u32* cur = nullptr) {
        const GuestAddr pp = out_ptr();
        const GuestAddr pm = alloc(4), pc = alloc(4);
        EXPECT_EQ(hr(MfIface::MediaBuffer, b, Lock, {pp, pm, pc}), S_OK_HR);
        if (max) *max = rd32(pm);
        if (cur) *cur = rd32(pc);
        return static_cast<GuestAddr>(rd_ptr(pp));
    }
};

TEST_P(MfBuffersTest, LengthsMatchRecording) {
    const Recording r = rec();
    for (u32 size : {0u, 1u, 4096u}) {
        const std::string p = "max=" + std::to_string(size) + " ";
        u32 created = 0;
        const GuestAddr b = make_memory(size, &created);
        EXPECT_EQ(created, r.row("MFCreateMemoryBuffer(" + std::to_string(size) + ")").hr);
        ASSERT_NE(b, 0u);
        u32 v = 0;
        Row row = r.row(p + "GetMaxLength");
        EXPECT_EQ(get_u32(MfIface::MediaBuffer, b, GetMaxLength, v), row.hr);
        EXPECT_EQ(std::to_string(v), row.rest);
        row = r.row(p + "GetCurrentLength initial");
        EXPECT_EQ(get_u32(MfIface::MediaBuffer, b, GetCurrentLength, v), row.hr);
        EXPECT_EQ(std::to_string(v), row.rest);
        EXPECT_EQ(hr(MfIface::MediaBuffer, b, SetCurrentLength, {size}), r.row(p + "SetCurrentLength(max)").hr);
        EXPECT_EQ(std::to_string(cur_of(b)), r.row(p + "GetCurrentLength after set max").rest);
        EXPECT_EQ(hr(MfIface::MediaBuffer, b, SetCurrentLength, {size + 1}), r.row(p + "SetCurrentLength(max+1)").hr);
        EXPECT_EQ(std::to_string(cur_of(b)), r.row(p + "GetCurrentLength after set max+1").rest);
        // refcount after create: AddRef then Release reports it.
        EXPECT_EQ(add_ref(MfIface::MediaBuffer, b) - 1, std::stoul(r.row(p + "refcount after create").rest));
        EXPECT_EQ(release(MfIface::MediaBuffer, b), 1u);
        EXPECT_EQ(release(MfIface::MediaBuffer, b), 0u);
    }
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
    EXPECT_TRUE(heap_live.empty());  // storage returned at final release
}

TEST_P(MfBuffersTest, LockNestingMatchesRecording) {
    const Recording r = rec();
    GuestAddr b = make_memory(64);
    ASSERT_EQ(hr(MfIface::MediaBuffer, b, SetCurrentLength, {10}), S_OK_HR);
    const GuestAddr pm = alloc(4), pc = alloc(4);
    EXPECT_EQ(hr(MfIface::MediaBuffer, b, Lock, {0, pm, pc}), r.row("Lock(NULL, ..)").hr);
    EXPECT_FALSE(pending_av());
    const GuestAddr pp = out_ptr();
    Row row = r.row("Lock(p, NULL max, NULL cur)");
    EXPECT_EQ(hr(MfIface::MediaBuffer, b, Lock, {pp, 0, 0}), row.hr);
    EXPECT_EQ(row.rest, untouched_ptr(pp) ? "untouched" : rd_ptr(pp) == 0 ? "null" : "set");
    EXPECT_EQ(hr(MfIface::MediaBuffer, b, Unlock), S_OK_HR);
    u32 max = 0, cur = 0;
    const GuestAddr first = lock(b, &max, &cur);
    EXPECT_EQ("max=" + std::to_string(max) + " cur=" + std::to_string(cur), r.row("Lock first").rest);
    const GuestAddr pp2 = out_ptr();
    row = r.row("Lock nested");
    EXPECT_EQ(hr(MfIface::MediaBuffer, b, Lock, {pp2, 0, 0}), row.hr);
    EXPECT_EQ(row.rest, rd_ptr(pp2) == first ? "same-pointer" : "other-pointer");
    EXPECT_EQ(hr(MfIface::MediaBuffer, b, Unlock), r.row("Unlock 1").hr);
    EXPECT_EQ(hr(MfIface::MediaBuffer, b, Unlock), r.row("Unlock 2").hr);
    EXPECT_EQ(hr(MfIface::MediaBuffer, b, Unlock), r.row("Unlock 3 unbalanced").hr);
    EXPECT_EQ(release(MfIface::MediaBuffer, b), 0u);
    b = make_memory(64);
    EXPECT_EQ(hr(MfIface::MediaBuffer, b, Unlock), r.row("Unlock without Lock").hr);
    EXPECT_EQ(release(MfIface::MediaBuffer, b), 0u);
}

TEST_P(MfBuffersTest, QueryInterfaceMatrix) {
    const Recording r = rec();
    const GuestAddr b = make_memory(64);
    const std::pair<const char*, MfGuid> rows[] = {
        {"IID_IMFMediaBuffer", MfObjectTable::iid(MfIface::MediaBuffer)},
        {"IID_IMF2DBuffer", MfObjectTable::iid(MfIface::Buffer2D)},
        {"IID_IMF2DBuffer2", MfObjectTable::iid(MfIface::Buffer2D2)},
        {"IID_IMFDXGIBuffer", IID_IMFDXGIBuffer},
        {"IID_IMFAttributes", MfObjectTable::iid(MfIface::Attributes)},
    };
    for (const auto& [name, iid] : rows) {
        auto [h, p] = qi(MfIface::MediaBuffer, b, iid);
        EXPECT_EQ(h, r.row(std::string("memory buffer QI ") + name).hr) << name;
        if (h == S_OK_HR) {
            EXPECT_EQ(p, b);
            (void)release(MfIface::MediaBuffer, b);
        } else {
            EXPECT_EQ(p, 0u);
        }
    }
    EXPECT_EQ(release(MfIface::MediaBuffer, b), 0u);
}

TEST_P(MfBuffersTest, RefcountsMatchRecording) {
    const Recording r = rec();
    const GuestAddr b = make_memory(64);
    EXPECT_EQ(std::to_string(add_ref(MfIface::MediaBuffer, b)), r.row("AddRef returns").rest);
    EXPECT_EQ(std::to_string(release(MfIface::MediaBuffer, b)), r.row("Release returns").rest);
    EXPECT_EQ(std::to_string(release(MfIface::MediaBuffer, b)), r.row("final Release returns").rest);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfBuffersTest, NullOutAndHugeAllocationMatchRecording) {
    const Recording r = rec();
    EXPECT_EQ(mgr.buffers().create_memory(marshaler, 16, 0), r.row("MFCreateMemoryBuffer(16, NULL)").hr);
    EXPECT_FALSE(pending_av());
    // 4 GiB: the storage comes from heap_alloc, which production backs with a
    // lazily committed region; record what was asked and never touch it.
    u64 asked = 0;
    mgr.services().heap_alloc = [&asked](u64 size, u32) -> GuestAddr {
        asked = size;
        return 0x0000000200000000ull;  // reserved, uncommitted (never written)
    };
    mgr.services().heap_free = [](GuestAddr) {};
    u32 h = 0;
    const GuestAddr b = make_memory(0xFFFFFFFFu, &h);
    EXPECT_EQ(h, r.row("MFCreateMemoryBuffer(0xFFFFFFFF)").hr);
    if (is64) {
        EXPECT_EQ(asked, 0xFFFFFFFFull);
        EXPECT_EQ(max_of(b), 0xFFFFFFFFu);
        EXPECT_EQ(release(MfIface::MediaBuffer, b), 0u);
    } else {
        EXPECT_EQ(asked, 0u);  // refused before any allocation
    }
}

TEST_P(MfBuffersTest, EveryAlignmentMaskAligned) {
    const Recording r = rec();
    const std::pair<const char*, u32> masks[] = {
        {"MF_1_BYTE_ALIGNMENT", 0}, {"MF_2_BYTE_ALIGNMENT", 1}, {"MF_4_BYTE_ALIGNMENT", 3},
        {"MF_8_BYTE_ALIGNMENT", 7}, {"MF_16_BYTE_ALIGNMENT", 15}, {"MF_32_BYTE_ALIGNMENT", 31},
        {"MF_64_BYTE_ALIGNMENT", 63}, {"MF_128_BYTE_ALIGNMENT", 127},
        {"MF_256_BYTE_ALIGNMENT", 255}, {"MF_512_BYTE_ALIGNMENT", 511}, {"5 (not a mask)", 5},
    };
    for (const auto& [name, mask] : masks) {
        heap_next += 1;  // misalign the bump so alignment is the buffer's doing
        const GuestAddr out = out_ptr();
        const Row row = r.row(std::string("MFCreateAlignedMemoryBuffer(1000, ") + name + ")");
        ASSERT_EQ(mgr.buffers().create_aligned(marshaler, 1000, mask, out), row.hr);
        const GuestAddr b = static_cast<GuestAddr>(rd_ptr(out));
        u32 max = 0;
        const GuestAddr data = lock(b, &max);
        EXPECT_EQ(std::to_string(max), word(row.rest, "max")) << name;
        if (mask != 5) EXPECT_EQ(word(row.rest, "aligned"), (data & mask) == 0 ? "1" : "0") << name;
        EXPECT_EQ(hr(MfIface::MediaBuffer, b, Unlock), S_OK_HR);
        EXPECT_EQ(release(MfIface::MediaBuffer, b), 0u);
    }
}

TEST_P(MfBuffersTest, WrapperMatchesRecording) {
    const Recording r = rec();
    const GuestAddr parent = make_memory(100);
    ASSERT_EQ(hr(MfIface::MediaBuffer, parent, SetCurrentLength, {100}), S_OK_HR);
    const GuestAddr out = out_ptr();
    EXPECT_EQ(mgr.buffers().create_wrapper(marshaler, parent, 10, 50, out),
              r.row("MFCreateMediaBufferWrapper(100-byte buffer, offset 10, length 50)").hr);
    const GuestAddr w = static_cast<GuestAddr>(rd_ptr(out));
    EXPECT_EQ(std::to_string(max_of(w)), r.row("wrapper GetMaxLength").rest);
    EXPECT_EQ(std::to_string(cur_of(w)), r.row("wrapper GetCurrentLength").rest);
    const GuestAddr pp = lock(parent);
    EXPECT_EQ(hr(MfIface::MediaBuffer, parent, Unlock), S_OK_HR);
    u32 max = 0, cur = 0;
    const GuestAddr wp = lock(w, &max, &cur);
    const std::string at = wp == pp + 10 ? "parent+10" : wp == pp ? "parent+0" : "other";
    EXPECT_EQ("at=" + at + " max=" + std::to_string(max) + " cur=" + std::to_string(cur),
              r.row("wrapper Lock").rest);
    ASSERT_TRUE(memory.write_u8(wp, 0x77).is_ok());
    EXPECT_EQ(hr(MfIface::MediaBuffer, w, Unlock), S_OK_HR);
    EXPECT_EQ(std::to_string(memory.read_u8(lock(parent) + 10).value() == 0x77 ? 1 : 0),
              r.row("wrapper write visible in parent at offset 10").rest);
    EXPECT_EQ(hr(MfIface::MediaBuffer, parent, Unlock), S_OK_HR);
    EXPECT_EQ(hr(MfIface::MediaBuffer, w, SetCurrentLength, {50}), r.row("wrapper SetCurrentLength(50)").hr);
    EXPECT_EQ(hr(MfIface::MediaBuffer, w, SetCurrentLength, {51}), r.row("wrapper SetCurrentLength(51)").hr);
    EXPECT_EQ(std::to_string(cur_of(parent)),
              r.row("parent GetCurrentLength after wrapper SetCurrentLength").rest);
    EXPECT_EQ(qi(MfIface::MediaBuffer, w, MfObjectTable::iid(MfIface::Buffer2D)).first,
              r.row("wrapper QI IID_IMF2DBuffer").hr);
    // "parent refcount held by wrapper -> 1" (refcount > 1 is true).
    const u32 parent_refs = add_ref(MfIface::MediaBuffer, parent) - 1;
    (void)release(MfIface::MediaBuffer, parent);
    EXPECT_EQ(parent_refs > 1 ? "1" : "0", r.row("parent refcount held by wrapper").rest);
    EXPECT_EQ(release(MfIface::MediaBuffer, w), 0u);
    EXPECT_EQ(add_ref(MfIface::MediaBuffer, parent), 2u);  // the wrapper's reference is gone
    (void)release(MfIface::MediaBuffer, parent);

    for (const auto& [name, off, len] : {std::tuple{"MFCreateMediaBufferWrapper(offset 90, length 20) past max", 90u, 20u},
                                         std::tuple{"MFCreateMediaBufferWrapper(offset 100, length 0)", 100u, 0u}}) {
        const GuestAddr o = out_ptr();
        EXPECT_EQ(mgr.buffers().create_wrapper(marshaler, parent, off, len, o), r.row(name).hr) << name;
        EXPECT_EQ(release(MfIface::MediaBuffer, static_cast<GuestAddr>(rd_ptr(o))), 0u);
    }
    const GuestAddr o = out_ptr();
    const u32 h = mgr.buffers().create_wrapper(marshaler, parent, 0, 0, o);
    const GuestAddr z = static_cast<GuestAddr>(rd_ptr(o));
    EXPECT_EQ(std::to_string(max_of(z)), word(r.row("MFCreateMediaBufferWrapper(offset 0, length 0)").rest, "max"));
    EXPECT_EQ(std::to_string(cur_of(z)), word(r.row("MFCreateMediaBufferWrapper(offset 0, length 0)").rest, "cur"));
    EXPECT_EQ(h, r.row("MFCreateMediaBufferWrapper(offset 0, length 0)").hr);
    EXPECT_EQ(release(MfIface::MediaBuffer, z), 0u);
    EXPECT_EQ(release(MfIface::MediaBuffer, parent), 0u);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfBuffersTest, WrapperNullParentRaisesAccessViolation) {
    const Recording r = rec();
    EXPECT_EQ(r.fact("MFCreateMediaBufferWrapper(NULL buffer): "), "exception c0000005");
    const GuestAddr o = out_ptr();
    EXPECT_NE(mgr.buffers().create_wrapper(marshaler, 0, 0, 10, o), S_OK_HR);
    EXPECT_TRUE(pending_av());
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfBuffersTest, WrapperLockWhileParentLocked) {
    const GuestAddr parent = make_memory(100);
    const GuestAddr o = out_ptr();
    ASSERT_EQ(mgr.buffers().create_wrapper(marshaler, parent, 10, 50, o), S_OK_HR);
    const GuestAddr w = static_cast<GuestAddr>(rd_ptr(o));
    const GuestAddr pp = lock(parent);
    EXPECT_EQ(lock(w), pp + 10);
    EXPECT_EQ(lock(w), pp + 10);  // nests
    EXPECT_EQ(hr(MfIface::MediaBuffer, w, Unlock), S_OK_HR);
    EXPECT_EQ(hr(MfIface::MediaBuffer, w, Unlock), S_OK_HR);
    EXPECT_EQ(hr(MfIface::MediaBuffer, parent, Unlock), S_OK_HR);
    EXPECT_EQ(cur_of(parent), 0u);  // a wrapper lock leaves the parent length alone
    EXPECT_EQ(release(MfIface::MediaBuffer, w), 0u);
    EXPECT_EQ(release(MfIface::MediaBuffer, parent), 0u);
}

TEST_P(MfBuffersTest, WrapperOverGuestBufferCallsItsVtable) {
    // A guest-implemented IMFMediaBuffer: Lock/Unlock go through its vtable.
    const GuestAddr guest = make_fake({MfObjectTable::iid(MfIface::MediaBuffer)});
    const GuestAddr storage = alloc(64);
    int locks = 0;
    fake(guest).slots[Lock] = [&](Marshaler& m, const u64* a, usize) {
        ++locks;
        EXPECT_TRUE(m.write_ptr(static_cast<GuestAddr>(a[1]), storage).is_ok());
        return S_OK_HR;
    };
    fake(guest).slots[Unlock] = [&](Marshaler&, const u64*, usize) { --locks; return S_OK_HR; };
    const GuestAddr o = out_ptr();
    ASSERT_EQ(mgr.buffers().create_wrapper(marshaler, guest, 4, 8, o), S_OK_HR);
    EXPECT_EQ(fake_refs(guest), 2u);
    const GuestAddr w = static_cast<GuestAddr>(rd_ptr(o));
    EXPECT_EQ(lock(w), storage + 4);
    EXPECT_EQ(locks, 1);
    EXPECT_EQ(hr(MfIface::MediaBuffer, w, Unlock), S_OK_HR);
    EXPECT_EQ(locks, 0);
    EXPECT_EQ(release(MfIface::MediaBuffer, w), 0u);
    EXPECT_EQ(fake_refs(guest), 1u);
}

TEST_P(MfBuffersTest, LegacyMatchesRecording) {
    const Recording r = rec();
    const GuestAddr mb = make_memory(100);
    ASSERT_EQ(hr(MfIface::MediaBuffer, mb, SetCurrentLength, {60}), S_OK_HR);
    const GuestAddr sample = make_fake({MfObjectTable::iid(MfIface::Sample)});
    GuestAddr o = out_ptr();
    EXPECT_EQ(mgr.buffers().create_legacy(marshaler, sample, mb, 10, o),
              r.row("MFCreateLegacyMediaBufferOnMFMediaBuffer(sample, 100-byte buffer cur 60, offset 10)").hr);
    const GuestAddr lb = static_cast<GuestAddr>(rd_ptr(o));
    const GuestAddr mp = lock(mb);
    EXPECT_EQ(hr(MfIface::MediaBuffer, mb, Unlock), S_OK_HR);
    const GuestAddr pp = out_ptr(), pl = alloc(4);
    const u32 gh = hr(MfIface::LegacyMediaBuffer, lb, LbGetBufferAndLength, {pp, pl});
    const GuestAddr lp = static_cast<GuestAddr>(rd_ptr(pp));
    const std::string at = lp == mp + 10 ? "buffer+10" : lp == mp ? "buffer+0" : "other";
    Row row = r.row("IMediaBuffer GetBufferAndLength");
    EXPECT_EQ(gh, row.hr);
    EXPECT_EQ("at=" + at + " length=" + std::to_string(rd32(pl)), row.rest);
    u32 v = 0;
    row = r.row("IMediaBuffer GetMaxLength");
    EXPECT_EQ(get_u32(MfIface::LegacyMediaBuffer, lb, LbGetMaxLength, v), row.hr);
    EXPECT_EQ(std::to_string(v), row.rest);
    EXPECT_EQ(hr(MfIface::LegacyMediaBuffer, lb, LbSetLength, {20}), r.row("IMediaBuffer SetLength(20)").hr);
    EXPECT_EQ(std::to_string(cur_of(mb)), r.row("IMFMediaBuffer GetCurrentLength after SetLength(20)").rest);
    EXPECT_EQ(hr(MfIface::LegacyMediaBuffer, lb, LbSetLength, {91}), r.row("IMediaBuffer SetLength(91)").hr);
    auto [hs, ps] = qi(MfIface::LegacyMediaBuffer, lb, MfObjectTable::iid(MfIface::Sample));
    row = r.row("IMediaBuffer QI IMFSample");
    EXPECT_EQ(hs, row.hr);
    EXPECT_EQ(row.rest, ps == sample ? "same" : "other");
    (void)fake_call(marshaler, sample, 2, std::vector<u64>{sample}.data(), 1);
    auto [hm, pm] = qi(MfIface::LegacyMediaBuffer, lb, MfObjectTable::iid(MfIface::MediaBuffer));
    EXPECT_EQ(hm, r.row("IMediaBuffer QI IMFMediaBuffer").hr);
    EXPECT_EQ(pm, 0u);
    // Learn: at least one GetBufferAndLength out must be non-NULL.
    EXPECT_EQ(hr(MfIface::LegacyMediaBuffer, lb, LbGetBufferAndLength, {0, 0}), E_POINTER_HR);
    EXPECT_EQ(fake_refs(sample), 2u);  // held by the DMO buffer
    EXPECT_EQ(release(MfIface::LegacyMediaBuffer, lb), 0u);
    EXPECT_EQ(fake_refs(sample), 1u);

    o = out_ptr();
    EXPECT_EQ(mgr.buffers().create_legacy(marshaler, 0, mb, 0, o),
              r.row("MFCreateLegacyMediaBufferOnMFMediaBuffer(NULL sample)").hr);
    const GuestAddr lb2 = static_cast<GuestAddr>(rd_ptr(o));
    EXPECT_EQ(qi(MfIface::LegacyMediaBuffer, lb2, MfObjectTable::iid(MfIface::Sample)).first,
              r.row("IMediaBuffer(no sample) QI IMFSample").hr);
    EXPECT_EQ(release(MfIface::LegacyMediaBuffer, lb2), 0u);
    ASSERT_EQ(hr(MfIface::MediaBuffer, mb, SetCurrentLength, {60}), S_OK_HR);
    for (const auto& [name, off] : {std::pair{"MFCreateLegacyMediaBufferOnMFMediaBuffer(offset 61, past current length 60)", 61u},
                                    std::pair{"MFCreateLegacyMediaBufferOnMFMediaBuffer(offset 101, past max)", 101u}}) {
        o = out_ptr();
        const u32 h = mgr.buffers().create_legacy(marshaler, sample, mb, off, o);
        EXPECT_EQ(h, r.row(name).hr) << name;
        if (h == S_OK_HR) EXPECT_EQ(release(MfIface::LegacyMediaBuffer, static_cast<GuestAddr>(rd_ptr(o))), 0u);
    }
    EXPECT_EQ(r.fact("MFCreateLegacyMediaBufferOnMFMediaBuffer(NULL buffer): "), "exception c0000005");
    o = out_ptr();
    EXPECT_NE(mgr.buffers().create_legacy(marshaler, sample, 0, 0, o), S_OK_HR);
    EXPECT_TRUE(pending_av());
    EXPECT_EQ(fake_refs(sample), 1u);
    EXPECT_EQ(add_ref(MfIface::MediaBuffer, mb), 2u);  // every DMO buffer let go of it
    (void)release(MfIface::MediaBuffer, mb);
    EXPECT_EQ(release(MfIface::MediaBuffer, mb), 0u);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfBuffersTest, LegacyOffsetPastCurrentLengthMatchesRecording) {
    // mf_m1_addenda_probe "Recorded-gap choices": the length is the current
    // length less the offset as a DWORD (it wraps), the maximum the maximum
    // less the offset, SetLength(n) makes the MF length offset + n.
    const Recording r = Recording::load("mf_m1_addenda_probe", is64 ? 64 : 32);
    enum : u32 { SetLength = 3, GetMaxLengthL = 4, GetBufferAndLength = 5 };
    const GuestAddr mb = make_memory(100);
    EXPECT_EQ(hr(MfIface::MediaBuffer, mb, SetCurrentLength, {60}), S_OK_HR);
    GuestAddr o = out_ptr();
    ASSERT_EQ(mgr.buffers().create_legacy(marshaler, 0, mb, 61, o), r.row("legacy offset 61 cur 60").hr);
    GuestAddr lb = static_cast<GuestAddr>(rd_ptr(o));
    auto bl = [&](GuestAddr b) {
        const GuestAddr pp = out_ptr(), pl = alloc(4);
        fill(pl, 4, 0xCC);
        const u32 h = hr(MfIface::LegacyMediaBuffer, b, GetBufferAndLength, {pp, pl});
        return std::to_string(h == S_OK_HR ? 0 : 1) + " length=" + std::to_string(rd32(pl));
    };
    EXPECT_EQ(bl(lb), "0 " + r.fact("legacy offset 61 cur 60 GetBufferAndLength -> 00000000 "));
    u32 v = 0;
    EXPECT_EQ(get_u32(MfIface::LegacyMediaBuffer, lb, GetMaxLengthL, v), S_OK_HR);
    EXPECT_EQ(std::to_string(v), r.row("legacy offset 61 cur 60 GetMaxLength").rest);
    EXPECT_EQ(hr(MfIface::LegacyMediaBuffer, lb, SetLength, {0}), r.row("legacy offset 61 SetLength(0)").hr);
    EXPECT_EQ(std::to_string(cur_of(mb)), r.row("legacy offset 61 SetLength(0) then MF current").rest);
    EXPECT_EQ(hr(MfIface::LegacyMediaBuffer, lb, SetLength, {5}), r.row("legacy offset 61 SetLength(5)").hr);
    EXPECT_EQ(std::to_string(cur_of(mb)), r.row("legacy offset 61 SetLength(5) then MF current").rest);
    EXPECT_EQ(hr(MfIface::MediaBuffer, mb, SetCurrentLength, {10}), S_OK_HR);
    EXPECT_EQ(bl(lb), "0 " + r.fact("legacy offset 61 cur 10 GetBufferAndLength -> 00000000 "));
    EXPECT_EQ(release(MfIface::LegacyMediaBuffer, lb), 0u);
    o = out_ptr();
    ASSERT_EQ(mgr.buffers().create_legacy(marshaler, 0, mb, 100, o), r.row("legacy offset 100 (= max)").hr);
    lb = static_cast<GuestAddr>(rd_ptr(o));
    EXPECT_EQ(bl(lb), "0 " + r.fact("legacy offset 100 GetBufferAndLength -> 00000000 "));
    EXPECT_EQ(get_u32(MfIface::LegacyMediaBuffer, lb, GetMaxLengthL, v), S_OK_HR);
    EXPECT_EQ(std::to_string(v), r.row("legacy offset 100 GetMaxLength").rest);
    EXPECT_EQ(release(MfIface::LegacyMediaBuffer, lb), 0u);
    EXPECT_EQ(release(MfIface::MediaBuffer, mb), 0u);
}

INSTANTIATE_TEST_SUITE_P(, MfBuffersTest, ::testing::Bool(), bits_name);

} // namespace

// ---- MFHeapAlloc / MFHeapFree (mf_platform_probe "MFHeapAlloc") -------------

namespace {

class MfHeapTest : public MfPlatformFixture {};

TEST_P(MfHeapTest, MatchesRecording) {
    const Recording r = Recording::load("mf_platform_probe", is64 ? 64 : 32);
    const u32 align = is64 ? 16u : 8u;
    const char* types[] = {"eAllocationTypeDynamic", "eAllocationTypeRT", "eAllocationTypePageable",
                           "eAllocationTypeIgnore", "7"};
    for (u64 size : {u64{0}, u64{1}, u64{4096}}) {
        for (const char* t : types) {
            heap_next += 4;  // misalign the bump: alignment must be MFHeapAlloc's doing
            const GuestAddr p = mgr.buffers().heap_alloc(marshaler, size, 0);
            const std::string row = "MFHeapAlloc(" + std::to_string(size) + ", 0, " + t + ")";
            EXPECT_EQ(std::string(p ? "nonnull" : "null") + " aligned_" + std::to_string(align) + "=" +
                          ((p % align) == 0 ? "1" : "0"),
                      [&] { const std::string l = r.row(row).line; return l.substr(l.find(" -> ") + 4); }()) << row;
            mgr.buffers().heap_free(p);
        }
    }
    const GuestAddr z = mgr.buffers().heap_alloc(marshaler, 4096, 0x8 /*HEAP_ZERO_MEMORY*/);
    bool zero = z != 0;
    for (u8 b : read_bytes(z, 4096)) zero = zero && b == 0;
    EXPECT_EQ(std::string(z ? "nonnull" : "null") + " zeroed=" + (zero ? "1" : "0"),
              r.fact("MFHeapAlloc(4096, HEAP_ZERO_MEMORY): "));
    mgr.buffers().heap_free(z);
    const GuestAddr huge = mgr.buffers().heap_alloc(marshaler, is64 ? ~u64{0} : 0xFFFFFFFFu, 0);
    EXPECT_EQ(huge ? "nonnull" : "null", r.fact("MFHeapAlloc(SIZE_MAX): "));
    mgr.buffers().heap_free(0);
    EXPECT_EQ(r.fact("MFHeapFree(NULL): "), "returns");
    EXPECT_TRUE(heap_live.empty());
}

INSTANTIATE_TEST_SUITE_P(, MfHeapTest, ::testing::Bool(), bits_name);

} // namespace
