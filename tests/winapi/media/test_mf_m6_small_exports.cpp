// CreateNamedPropertyStore, MFRequireProtectedEnvironment, MFIsFormatYUV,
// MFGetTopoNodeCurrentType's NULL arguments and the live table refusals,
// replaying mf_m6_session_probe{64,32}.expected section == Small exports
// (tools/oracle_probe/mf_m6_small_sections.c). Each test runs the probe's own
// sequence, prints its rows in the probe's format and compares them with the
// recorded lines.
//
// The store keeps its values with the injected PropVariantCopy /
// PropVariantClear (ole32's in production); the test's stand-ins follow
// ole32's measured rules (winapi/com/ole32/com_propvariant.cpp: an invalid
// VARTYPE is DISP_E_BADVARTYPE with the destination untouched, a NULL
// source E_INVALIDARG, interfaces AddRef'd, strings duplicated) for the
// VARTYPEs the probe sets. The VT_VECTOR row with NULL elements is
// PropVariantCopy's own behaviour and is not replayed here.
#include "mf_platform_fixture.hpp"
#include "mf_oracle_replay.hpp"

#include "winapi/media/mf/mf_property_stores.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mf/mf_format_yuv.hpp"
#include "winapi/media/mf/mf_protected_environment.hpp"
#include "winapi/media/mf/mf_simple_type_handler.hpp"
#include "winapi/media/mf/mf_topology.hpp"
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "vitreo/com_iids.hpp"
#include "winapi/media/media_iids.hpp"

#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

namespace ms = vitreo::winapi::mfsession;

// INamedPropertyStore (propsys.h).
enum : u32 { GetNamedValue = 3, SetNamedValue, GetNameCount, GetNameAt };
// VARENUM (wtypes.h).
enum : u16 { kVtEmpty = 0, kVtI4 = 3, kVtBool = 11, kVtUnknown = 13, kVtUi4 = 19, kVtLpwstr = 31, kVtVector = 0x1000 };
constexpr u32 kDispEBadVarType = 0x80020008u;

constexpr MfGuid kIidIPropertyStoreCache = mf_guid(0x3017056d, 0x9a91, 0x4e90, 0x93, 0x7d, 0x74, 0x6c, 0x72, 0xab, 0xbf, 0x4f);
constexpr MfGuid kIidIPersistSerializedPropStorage = mf_guid(0xe318ad57, 0x0aa0, 0x450f, 0xac, 0xa5, 0x6f, 0xab, 0x71, 0x03, 0xd9, 0x17);

std::string fmt(const char* f, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}
std::string narrow(const std::u16string& s) {
    std::string o;
    for (char16_t c : s) o.push_back(static_cast<char>(c));
    return o;
}

class MfM6SmallExportsTest : public MfPlatformFixture {
protected:
    void SetUp() override {
        MfPlatformFixture::SetUp();
        rec = Recording::load("mf_m6_session_probe", is64 ? 64 : 32);
        MfPlatServices& s = mgr.services();
        s.prop_variant_copy = [this](Marshaler& m, GuestAddr dst, GuestAddr src) { return pv_copy(m, dst, src); };
        s.prop_variant_clear = [this](Marshaler& m, GuestAddr pv) { return pv_clear(m, pv); };
        s.bstr_alloc = [this](Marshaler&, std::u16string_view text) -> GuestAddr {
            // BSTR: a DWORD byte length, then the characters and a NUL.
            const GuestAddr p = mgr.runtime().task_alloc(4 + (text.size() + 1) * 2);
            if (p == 0) return 0;
            EXPECT_TRUE(memory.write_u32(p, static_cast<u32>(text.size() * 2)).is_ok());
            for (usize i = 0; i <= text.size(); ++i)
                EXPECT_TRUE(memory.write_u16(p + 4 + i * 2, i < text.size() ? text[i] : 0).is_ok());
            return p + 4;
        };
    }

    // ---- ole32 stand-ins ------------------------------------------------------
    u32 pv_bytes() const { return is64 ? 24u : 16u; }
    u32 pv_copy(Marshaler& m, GuestAddr dst, GuestAddr src) {
        if (dst == 0 || src == 0) return E_INVALIDARG_HR;
        const u16 vt = m.read_u16(src).value_or(0xFFFF);
        std::vector<u8> b(pv_bytes());
        EXPECT_TRUE(memory.read_bytes(src, b.data(), b.size()).is_ok());
        switch (vt) {
            case kVtEmpty: case kVtI4: case kVtBool: case kVtUi4: break;
            case kVtUnknown: mgr.runtime().add_ref(m, static_cast<GuestAddr>(m.read_ptr(src + 8).value_or(0))); break;
            case kVtLpwstr: {
                const GuestAddr from = static_cast<GuestAddr>(m.read_ptr(src + 8).value_or(0));
                usize n = 0;
                while (m.read_u16(from + n * 2).value_or(0) != 0) ++n;
                const GuestAddr to = mgr.runtime().task_alloc((n + 1) * 2);
                const std::vector<u8> s = read_bytes(from, (n + 1) * 2);
                EXPECT_TRUE(memory.write_bytes(to, s.data(), s.size()).is_ok());
                for (u32 i = 0; i < ptr_size(); ++i) b[8 + i] = static_cast<u8>(static_cast<u64>(to) >> (8 * i));
                break;
            }
            default: return kDispEBadVarType;
        }
        EXPECT_TRUE(memory.write_bytes(dst, b.data(), b.size()).is_ok());
        return S_OK_HR;
    }
    u32 pv_clear(Marshaler& m, GuestAddr pv) {
        const u16 vt = m.read_u16(pv).value_or(0);
        const GuestAddr p = static_cast<GuestAddr>(m.read_ptr(pv + 8).value_or(0));
        if (vt == kVtUnknown) (void)mgr.runtime().release(m, p);
        if (vt == kVtLpwstr) mgr.runtime().task_free(p);
        fill(pv, pv_bytes(), 0);
        return S_OK_HR;
    }

    // ---- guest data -----------------------------------------------------------
    GuestAddr wstr(const std::u16string& s) {
        const GuestAddr p = alloc((s.size() + 1) * 2);
        for (usize i = 0; i <= s.size(); ++i)
            EXPECT_TRUE(memory.write_u16(p + i * 2, i < s.size() ? s[i] : 0).is_ok());
        return p;
    }
    GuestAddr pv(u16 vt, u64 value) {
        const GuestAddr p = alloc(24);
        fill(p, 24, 0);
        EXPECT_TRUE(memory.write_u16(p, vt).is_ok());
        EXPECT_TRUE(marshaler.write_ptr(p + 8, value).is_ok());
        return p;
    }
    std::u16string read_w(GuestAddr p) {
        std::u16string s;
        for (usize i = 0; p != 0 && i < 4096; ++i) {
            const u16 c = memory.read_u16(p + i * 2).value();
            if (c == 0) break;
            s.push_back(static_cast<char16_t>(c));
        }
        return s;
    }
    std::string vt_text(GuestAddr v) {
        const u16 vt = memory.read_u16(v).value();
        switch (vt) {
            case kVtEmpty: return "VT_EMPTY";
            case kVtUi4: return fmt("VT_UI4 %u", rd32(v + 8));
            case kVtI4: return fmt("VT_I4 %d", static_cast<i32>(rd32(v + 8)));
            case kVtBool: return fmt("VT_BOOL %d", static_cast<int>(static_cast<i16>(memory.read_u16(v + 8).value())));
            case kVtLpwstr: return "VT_LPWSTR " + narrow(read_w(static_cast<GuestAddr>(rd_ptr(v + 8))));
            default: return fmt("vt %u", vt);
        }
    }

    // ---- transcript -----------------------------------------------------------
    std::vector<std::string> lines;
    void put(const std::string& l) { lines.push_back(l); }
    void row(const std::string& name, u32 h) { put(fmt("%s -> %08x", name.c_str(), h)); }
    void rowv(const std::string& name, u32 h, u64 v) {
        if (v == 0xCCCCCCCCull) put(fmt("%s -> %08x unchanged", name.c_str(), h));
        else put(fmt("%s -> %08x %llu", name.c_str(), h, static_cast<unsigned long long>(v)));
    }
    void rowt(const std::string& name, u32 h, const std::string& t) { put(fmt("%s -> %08x %s", name.c_str(), h, t.c_str())); }
    /// The recorded lines of == Small exports from @p first up to (not
    /// including) the first line starting with @p stop, minus @p skip.
    std::vector<std::string> recorded(const std::string& first, const std::string& stop,
                                      const std::vector<std::string>& skip = {}) {
        std::vector<std::string> out;
        bool on = false;
        for (const auto& l : rec.section("Small exports")) {
            if (!on && l.rfind(first, 0) == 0) on = true;
            if (on && !stop.empty() && l.rfind(stop, 0) == 0) break;
            if (!on) continue;
            bool skipped = false;
            for (const auto& s : skip) skipped = skipped || l.rfind(s, 0) == 0;
            if (!skipped) out.push_back(l);
        }
        return out;
    }
    void compare(const std::vector<std::string>& want) {
        ASSERT_FALSE(want.empty());
        const usize n = std::max(want.size(), lines.size());
        for (usize i = 0; i < n; ++i) {
            const std::string w = i < want.size() ? want[i] : "(missing)";
            const std::string g = i < lines.size() ? lines[i] : "(missing)";
            EXPECT_EQ(g, w) << "line " << i;
        }
    }

    // ---- the store ------------------------------------------------------------
    GuestAddr ns{0};
    u32 call(u32 slot, std::vector<u64> a) { return hr(MfIface::NamedPropertyStore, ns, slot, std::move(a)); }
    void get_row(const std::string& name, const std::u16string& key) {
        const GuestAddr v = alloc(24);
        fill(v, 24, 0);
        EXPECT_TRUE(memory.write_u16(v, 0xCCCC).is_ok());
        const u32 h = call(GetNamedValue, {wstr(key), v});
        const u16 vt = memory.read_u16(v).value();
        rowt(name, h, vt == 0xCCCC ? "unchanged" : vt_text(v));
        if (vt != 0xCCCC) (void)pv_clear(marshaler, v);
    }
    void names_row(const std::string& prefix) {
        const GuestAddr n = alloc(4);
        EXPECT_TRUE(memory.write_u32(n, 0xCCCCCCCCu).is_ok());
        const u32 h = call(GetNameCount, {n});
        rowv(prefix + " GetNameCount", h, rd32(n));
        std::string list;
        for (u32 i = 0; i < rd32(n); ++i) {
            const GuestAddr b = out_ptr();
            EXPECT_TRUE(marshaler.write_ptr(b, 0).is_ok());
            const u32 hh = call(GetNameAt, {i, b});
            const GuestAddr bstr = static_cast<GuestAddr>(rd_ptr(b));
            const u32 len = bstr ? rd32(bstr - 4) / 2 : 0;
            list += fmt("%s%08x:%s(len %u)", i ? " " : "", hh, bstr ? narrow(read_w(bstr)).c_str() : "(null)", len);
            if (bstr) mgr.runtime().task_free(bstr - 4);  // SysFreeString
        }
        put(prefix + " names: " + list);
    }
    void name_at_row(const std::string& name, u32 index) {
        const GuestAddr b = out_ptr();
        const u32 h = call(GetNameAt, {index, b});
        const u64 v = rd_ptr(b);
        rowt(name, h, untouched_ptr(b) ? "unchanged" : (v ? "non-null" : "null"));
        if (v != 0 && !untouched_ptr(b)) mgr.runtime().task_free(static_cast<GuestAddr>(v) - 4);
    }
    u32 refcount(GuestAddr cell) {
        (void)mgr.table().add_ref(cell);
        return mgr.table().release(marshaler, cell);
    }

    Recording rec;
};

TEST_P(MfM6SmallExportsTest, NamedPropertyStoreRowsReplay) {
    const std::set<GuestAddr> task_before = task_live;
    row("CreateNamedPropertyStore(NULL)", mf_create_named_property_store(mgr, marshaler, 0));
    const GuestAddr out = out_ptr();
    row("CreateNamedPropertyStore", mf_create_named_property_store(mgr, marshaler, out));
    ns = static_cast<GuestAddr>(rd_ptr(out));
    ASSERT_NE(ns, 0u);
    rowv("named refcount", S_OK_HR, refcount(ns));
    const std::pair<const char*, MfGuid> qis[] = {
        {"{71604b0f-97b0-4764-8577-2f13e98a1422}", ms::IID_INamedPropertyStore},
        {"IID_IPropertyStore", kIID_IPropertyStore},
        {"{3017056d-9a91-4e90-937d-746c72abbf4f}", kIidIPropertyStoreCache},
        {"{00000109-0000-0000-c000-000000000046}", kIID_IPersistStream},
        {"{e318ad57-0aa0-450f-aca5-6fab7103d917}", kIidIPersistSerializedPropStorage},
        {"{00000003-0000-0000-c000-000000000046}", kIID_IMarshal},
        {"IID_IMFAttributes", kIID_IMFAttributes},
    };
    for (const auto& [label, iid] : qis) {
        auto [h, p] = qi(MfIface::NamedPropertyStore, ns, iid);
        row(std::string("named QI ") + label, h);
        if (h == S_OK_HR) (void)mgr.table().release(marshaler, p);
    }
    names_row("named empty");
    row("named GetNameCount(NULL)", call(GetNameCount, {0}));
    name_at_row("named empty GetNameAt(0)", 0);
    row("named GetNameAt(0, NULL)", call(GetNameAt, {0, 0}));
    get_row("named GetNamedValue absent", u"absent");
    row("named GetNamedValue(NULL name)", call(GetNamedValue, {0, pv(kVtEmpty, 0)}));
    row("named GetNamedValue(NULL value)", call(GetNamedValue, {wstr(u"absent"), 0}));

    row("named SetNamedValue Alpha VT_UI4 7", call(SetNamedValue, {wstr(u"Alpha"), pv(kVtUi4, 7)}));
    row("named SetNamedValue beta VT_I4 -3", call(SetNamedValue, {wstr(u"beta"), pv(kVtI4, 0xFFFFFFFDu)}));
    row("named SetNamedValue Gamma VT_LPWSTR", call(SetNamedValue, {wstr(u"Gamma"), pv(kVtLpwstr, wstr(u"text"))}));
    row("named SetNamedValue delta VT_BOOL", call(SetNamedValue, {wstr(u"delta"), pv(kVtBool, 0xFFFF)}));
    row("named SetNamedValue empty name", call(SetNamedValue, {wstr(u""), pv(kVtUi4, 1)}));
    row("named SetNamedValue(NULL name)", call(SetNamedValue, {0, pv(kVtUi4, 1)}));
    row("named SetNamedValue(NULL value)", call(SetNamedValue, {wstr(u"eps"), 0}));
    names_row("named after sets");
    get_row("named GetNamedValue Alpha", u"Alpha");
    get_row("named GetNamedValue ALPHA", u"ALPHA");
    get_row("named GetNamedValue beta", u"beta");
    get_row("named GetNamedValue Gamma", u"Gamma");
    get_row("named GetNamedValue delta", u"delta");
    get_row("named GetNamedValue empty name", u"");
    get_row("named GetNamedValue eps (set with NULL value)", u"eps");
    name_at_row("named GetNameAt(count)", 6);
    row("named SetNamedValue Alpha again VT_UI4 9", call(SetNamedValue, {wstr(u"Alpha"), pv(kVtUi4, 9)}));
    row("named SetNamedValue ALPHA VT_UI4 10", call(SetNamedValue, {wstr(u"ALPHA"), pv(kVtUi4, 10)}));
    names_row("named after re-set");
    get_row("named GetNamedValue Alpha after re-set", u"Alpha");
    row("named SetNamedValue beta VT_EMPTY", call(SetNamedValue, {wstr(u"beta"), pv(kVtEmpty, 0)}));
    names_row("named after VT_EMPTY");
    get_row("named GetNamedValue beta after VT_EMPTY", u"beta");
    {
        const GuestAddr t = out_ptr();
        ASSERT_EQ(mgr.create_object(marshaler, MfIface::MediaType, t), S_OK_HR);
        const GuestAddr obj = static_cast<GuestAddr>(rd_ptr(t));
        rowv("named VT_UNKNOWN object refcount before", S_OK_HR, refcount(obj));
        row("named SetNamedValue zeta VT_UNKNOWN", call(SetNamedValue, {wstr(u"zeta"), pv(kVtUnknown, obj)}));
        rowv("named VT_UNKNOWN object refcount after set", S_OK_HR, refcount(obj));
        const GuestAddr g = alloc(24);
        fill(g, 24, 0);
        const u32 h = call(GetNamedValue, {wstr(u"zeta"), g});
        rowt("named GetNamedValue zeta", h,
             memory.read_u16(g).value() == kVtUnknown ? (rd_ptr(g + 8) == obj ? "same" : "other") : vt_text(g));
        rowv("named VT_UNKNOWN object refcount after get", S_OK_HR, refcount(obj));
        (void)pv_clear(marshaler, g);
        row("named SetNamedValue zeta VT_UI4 2", call(SetNamedValue, {wstr(u"zeta"), pv(kVtUi4, 2)}));
        rowv("named VT_UNKNOWN object refcount after replace", S_OK_HR, refcount(obj));
        (void)mgr.table().release(marshaler, obj);
    }
    row("named SetNamedValue theta vt 0x7fff", call(SetNamedValue, {wstr(u"theta"), pv(0x7FFF, 1)}));
    // iota (VT_VECTOR | VT_UI4, NULL elements): PropVariantCopy's behaviour,
    // set here with a valid vector so the name list matches.
    {
        const GuestAddr v = alloc(24);
        fill(v, 24, 0);
        ASSERT_TRUE(memory.write_u16(v, kVtUi4).is_ok());
        (void)call(SetNamedValue, {wstr(u"iota"), v});
    }
    names_row("named after odd types");
    get_row("named GetNamedValue theta", u"theta");
    rowv("named final release", S_OK_HR, mgr.table().release(marshaler, ns));
    compare(recorded("CreateNamedPropertyStore(NULL)", "MFRequireProtectedEnvironment",
                     {"named SetNamedValue iota"}));
    EXPECT_EQ(task_live, task_before);  // every slot, string and BSTR freed
}

TEST_P(MfM6SmallExportsTest, ProtectedEnvironmentRowsReplay) {
    // IMFPresentationDescriptor::DeselectStream 36 (mfidl.h).
    const auto make_pd = [&](int streams, int protect_index, u64 protect_value, int deselect, bool as_u64) {
        std::vector<GuestAddr> sds;
        for (int i = 0; i < streams; ++i) {
            const GuestAddr t = out_ptr();
            EXPECT_EQ(mgr.create_object(marshaler, MfIface::MediaType, t), S_OK_HR);
            const GuestAddr types = alloc(8);
            EXPECT_TRUE(marshaler.write_ptr(types, rd_ptr(t)).is_ok());
            const GuestAddr sd = out_ptr();
            EXPECT_EQ(mgr.descriptors().create_stream_descriptor(marshaler, static_cast<u32>(i), 1, types, sd), S_OK_HR);
            const GuestAddr s = static_cast<GuestAddr>(rd_ptr(sd));
            if (i == protect_index) {
                std::vector<u64> a{put_guid(ms::MF_SD_PROTECTED)};
                if (as_u64) {
                    push64(a, protect_value);
                    EXPECT_EQ(hr(MfIface::StreamDescriptor, s, 22, a), S_OK_HR);  // SetUINT64
                } else {
                    a.push_back(protect_value);
                    EXPECT_EQ(hr(MfIface::StreamDescriptor, s, 21, a), S_OK_HR);  // SetUINT32
                }
            }
            (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(t)));
            sds.push_back(s);
        }
        const GuestAddr arr = alloc(16);
        for (usize i = 0; i < sds.size(); ++i) EXPECT_TRUE(marshaler.write_ptr(arr + i * ptr_size(), sds[i]).is_ok());
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.descriptors().create_presentation_descriptor(marshaler, static_cast<u32>(streams),
                                                                    streams ? arr : 0, out), S_OK_HR);
        const GuestAddr pd = static_cast<GuestAddr>(rd_ptr(out));
        if (deselect >= 0) EXPECT_EQ(hr(MfIface::PresentationDescriptor, pd, 36, {static_cast<u64>(deselect)}), S_OK_HR);
        for (GuestAddr s : sds) (void)mgr.table().release(marshaler, s);
        return pd;
    };
    const auto run = [&](const std::string& name, GuestAddr pd) {
        row(name, mf_require_protected_environment(mgr, marshaler, pd));
        (void)mgr.table().release(marshaler, pd);
    };
    (void)mf_require_protected_environment(mgr, marshaler, 0);
    EXPECT_TRUE(pending_av());
    clear_pending();
    put("MFRequireProtectedEnvironment(NULL): exception c0000005");
    run("MFRequireProtectedEnvironment no streams", make_pd(0, -1, 0, -1, false));
    run("MFRequireProtectedEnvironment two clear streams", make_pd(2, -1, 0, -1, false));
    run("MFRequireProtectedEnvironment stream 1 protected selected", make_pd(2, 1, 1, -1, false));
    run("MFRequireProtectedEnvironment stream 1 protected deselected", make_pd(2, 1, 1, 1, false));
    run("MFRequireProtectedEnvironment MF_SD_PROTECTED 0", make_pd(2, 0, 0, -1, false));
    run("MFRequireProtectedEnvironment MF_SD_PROTECTED 2", make_pd(2, 0, 2, -1, false));
    {
        const GuestAddr pd = make_pd(2, -1, 0, -1, false);
        EXPECT_EQ(hr(MfIface::PresentationDescriptor, pd, 21, {put_guid(ms::MF_SD_PROTECTED), 1}), S_OK_HR);
        run("MFRequireProtectedEnvironment MF_SD_PROTECTED on the PD only", pd);
    }
    run("MFRequireProtectedEnvironment MF_SD_PROTECTED as UINT64 1", make_pd(2, 0, 1, -1, true));
    compare(recorded("MFRequireProtectedEnvironment(NULL)", "MFIsFormatYUV"));
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfM6SmallExportsTest, ProtectedEnvironmentThroughAGuestDescriptor) {
    // A guest descriptor is read through its vtable: count 1, stream 0 with
    // MF_SD_PROTECTED = 1 answered by GetUINT32.
    const GuestAddr sd = make_fake({ms::IID_IMFStreamDescriptor});
    fake(sd).slots[7] = [&](Marshaler& m, const u64* a, usize) -> u32 {
        MfGuid g;
        EXPECT_TRUE(MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), g));
        if (g != ms::MF_SD_PROTECTED) return 0xC00D36E6u;  // MF_E_ATTRIBUTENOTFOUND
        return m.write_u32(static_cast<GuestAddr>(a[2]), 1).is_ok() ? S_OK_HR : E_POINTER_HR;
    };
    const GuestAddr pd = make_fake({ms::IID_IMFPresentationDescriptor});
    fake(pd).slots[33] = [&](Marshaler& m, const u64* a, usize) -> u32 {
        return m.write_u32(static_cast<GuestAddr>(a[1]), 1).is_ok() ? S_OK_HR : E_POINTER_HR;
    };
    fake(pd).slots[34] = [&](Marshaler& m, const u64* a, usize) -> u32 {
        (void)m.write_u32(static_cast<GuestAddr>(a[2]), 0);
        fake(sd).refs++;
        return m.write_ptr(static_cast<GuestAddr>(a[3]), sd).is_ok() ? S_OK_HR : E_POINTER_HR;
    };
    EXPECT_EQ(mf_require_protected_environment(mgr, marshaler, pd), S_OK_HR);
    EXPECT_EQ(fake(sd).refs, 1u);  // the descriptor's reference is released
}

TEST_P(MfM6SmallExportsTest, IsFormatYuvRowsReplay) {
    // The probe's candidate list (mf_m6_small_sections.c k_fourcc_candidates).
    const char* const cands[] = {
        "AI44", "IA44", "AYUV", "YUY2", "YVYU", "UYVY", "Y422", "YUNV", "V422", "HDYC", "NV11", "NV12", "NV21",
        "YV12", "I420", "IYUV", "YVU9", "YUV9", "IMC1", "IMC2", "IMC3", "IMC4", "Y41P", "Y41T", "Y42T", "Y211",
        "CLJR", "I422", "I444", "Y444", "Y800", "Y8  ", "GREY", "L8  ", "P010", "P016", "P210", "P216", "v210",
        "v216", "v410", "Y210", "Y216", "Y410", "Y416", "V216", "V410", "Y411", "NV24", "Y42B", "Y420", "420O",
        "Y440", "MJPG", "H264", "DXT1", "ARGB", "RGBA", "AYU2", "YV24", "AV12", "AYUY", "Y422", "UYNV", "YUYV",
        "YVY2", "NV16", "NV61", "YV16", "P416", "P410", "Y41B",
    };
    std::string numeric;
    for (u32 i = 0; i <= 1000; ++i)
        if (const u32 r = mf_is_format_yuv(i); r != 0) numeric += fmt("%s%u=%u", numeric.empty() ? "" : " ", i, r);
    put("MFIsFormatYUV numeric 0..1000 true: " + (numeric.empty() ? std::string("none") : numeric));
    std::string list;
    for (const char* c : cands) {
        const u32 f = static_cast<u32>(static_cast<u8>(c[0])) | (static_cast<u32>(static_cast<u8>(c[1])) << 8) |
                      (static_cast<u32>(static_cast<u8>(c[2])) << 16) | (static_cast<u32>(static_cast<u8>(c[3])) << 24);
        list += fmt("%s%s=%u", list.empty() ? "" : " ", c, mf_is_format_yuv(f));
    }
    list += fmt(" ffffffff=%u 7fffffff=%u", mf_is_format_yuv(0xFFFFFFFFu), mf_is_format_yuv(0x7FFFFFFFu));
    put("MFIsFormatYUV fourcc: " + list);
    compare(recorded("MFIsFormatYUV numeric", "evr MFGetPlaneSize"));
}

TEST_P(MfM6SmallExportsTest, TopoNodeCurrentTypeNullRowsReplay) {
    const GuestAddr out = out_ptr();
    const u32 h = mf_get_topo_node_current_type(mgr, marshaler, 0, 0, 0, out);
    rowt("MFGetTopoNodeCurrentType(NULL node)", h, untouched_ptr(out) ? "unchanged" : (rd_ptr(out) ? "non-null" : "null"));
    const GuestAddr node = out_ptr();
    ASSERT_EQ(mf_create_topology_node(mgr, marshaler, 0 /* MF_TOPOLOGY_OUTPUT_NODE */, node), S_OK_HR);
    const GuestAddr n = static_cast<GuestAddr>(rd_ptr(node));
    row("MFGetTopoNodeCurrentType(output node, NULL out)", mf_get_topo_node_current_type(mgr, marshaler, n, 0, 0, 0));
    row("MFGetTopoNodeCurrentType(output node, output, NULL out)",
        mf_get_topo_node_current_type(mgr, marshaler, n, 0, 1, 0));
    (void)mgr.table().release(marshaler, n);
    compare(recorded("MFGetTopoNodeCurrentType(NULL node)", "MFCreateVideoSampleFromSurface"));
}


// == Simple type handler (winoracle, tools/oracle_probe/mf_m6_small_sections.c
// section_simple_type_handler), in the probe's order.
TEST_P(MfM6SmallExportsTest, SimpleTypeHandlerRowsReplay) {
    using namespace mfguid;
    namespace ms = mfsession;
    enum : u32 { IsSup = 3, Count, ByIndex, SetCur, GetCur, Major };
    auto type = [&](std::vector<std::pair<MfGuid, MfGuid>> g, std::vector<std::pair<MfGuid, u64>> u64s = {},
                    std::vector<std::pair<MfGuid, u32>> u32s = {}) {
        auto t = std::make_shared<MfMediaTypeObject>(mgr.runtime());
        const GuestAddr c = mgr.table().create(marshaler, t, MfIface::MediaType);
        for (auto& [k, v] : g) t->attrs.set_guid(marshaler, k, v);
        for (auto& [k, v] : u64s) t->attrs.set_u64(marshaler, k, v);
        for (auto& [k, v] : u32s) t->attrs.set_u32(marshaler, k, v);
        return c;
    };
    const u64 qcif = (176ull << 32) | 144;
    const GuestAddr o0 = out_ptr();
    row("sth MFCreateSimpleTypeHandler(NULL)", mf_create_simple_type_handler(mgr, marshaler, 0));
    row("sth MFCreateSimpleTypeHandler", mf_create_simple_type_handler(mgr, marshaler, o0));
    const GuestAddr h = static_cast<GuestAddr>(rd_ptr(o0));
    for (const auto& [iid, n] : std::vector<std::pair<MfGuid, std::string>>{
             {ms::IID_IMFMediaTypeHandler, "IMFMediaTypeHandler"}, {MfObjectTable::iid(MfIface::Attributes), "IMFAttributes"},
             {ms::IID_IMFMediaEventGenerator, "IMFMediaEventGenerator"}, {ms::IID_IMFGetService, "IMFGetService"},
             {MfObjectTable::iid(MfIface::Shutdown), "IMFShutdown"},
             {kIID_IMarshal, "IMarshal"}}) {
        auto [hq, p] = qi(MfIface::MediaTypeHandler, h, iid);
        row("sth QI " + n, hq);
        if (hq == S_OK_HR) (void)mgr.table().release(marshaler, p);
    }
    auto state = [&](const std::string& tag, GuestAddr expect) {
        const GuestAddr n = alloc(4);
        fill(n, 4, 0xCC);
        const u32 hc = hr(MfIface::MediaTypeHandler, h, Count, {n});
        rowv("sth " + tag + " GetMediaTypeCount", hc, rd32(n));
        auto obj = [&](const std::string& name, u32 slot, std::vector<u64> a, GuestAddr out) {
            const u32 r = hr(MfIface::MediaTypeHandler, h, slot, a);
            std::string t;
            if (pending_av()) {
                clear_pending();
                t = "exception";
            } else if (untouched_ptr(out)) {
                t = "unchanged";
            } else {
                const GuestAddr got = static_cast<GuestAddr>(rd_ptr(out));
                t = got == 0 ? "null" : (got == expect ? "same" : "other");
                if (got && r == S_OK_HR) (void)mgr.table().release(marshaler, got);
            }
            rowt("sth " + tag + " " + name, r, t);
        };
        GuestAddr o = out_ptr();
        obj("GetMediaTypeByIndex(0)", ByIndex, {0, o}, o);
        o = out_ptr();
        obj("GetMediaTypeByIndex(1)", ByIndex, {1, o}, o);
        o = out_ptr();
        obj("GetCurrentMediaType", GetCur, {o}, o);
        const GuestAddr g = alloc(16);
        fill(g, 16, 0xCC);
        const u32 hm = hr(MfIface::MediaTypeHandler, h, Major, {g});
        MfGuid mg{};
        (void)memory.read_bytes(g, reinterpret_cast<u8*>(&mg), 16);
        rowt("sth " + tag + " GetMajorType", hm,
             rd32(g) == 0xCCCCCCCCu ? "unchanged" : (mg == MFMediaType_Video ? "MFMediaType_Video" : mg == MFMediaType_Audio ? "MFMediaType_Audio" : "?"));
    };
    auto supported = [&](const std::string& name, GuestAddr t) {
        const GuestAddr c = out_ptr();
        const u32 r = hr(MfIface::MediaTypeHandler, h, IsSup, {t, c});
        rowt("sth IsMediaTypeSupported " + name, r,
             untouched_ptr(c) ? "closest unchanged" : (rd_ptr(c) ? "closest set" : "closest null"));
        row("sth IsMediaTypeSupported " + name + " (NULL closest)", hr(MfIface::MediaTypeHandler, h, IsSup, {t, 0}));
    };
    state("empty", 0);
    const GuestAddr v = type({{MF_MT_MAJOR_TYPE, MFMediaType_Video}, {MF_MT_SUBTYPE, MFVideoFormat_NV12}}, {{MF_MT_FRAME_SIZE, qcif}});
    supported("NV12 176x144 empty", v);
    row("sth IsMediaTypeSupported(NULL) empty", hr(MfIface::MediaTypeHandler, h, IsSup, {0, 0}));
    row("sth SetCurrentMediaType(NULL)", hr(MfIface::MediaTypeHandler, h, SetCur, {0}));
    row("sth SetCurrentMediaType NV12 176x144", hr(MfIface::MediaTypeHandler, h, SetCur, {v}));
    state("typed", v);
    const GuestAddr copy = type({{MF_MT_MAJOR_TYPE, MFMediaType_Video}, {MF_MT_SUBTYPE, MFVideoFormat_NV12}}, {{MF_MT_FRAME_SIZE, qcif}});
    const GuestAddr other = type({{MF_MT_MAJOR_TYPE, MFMediaType_Video}, {MF_MT_SUBTYPE, MFVideoFormat_NV12}},
                                 {{MF_MT_FRAME_SIZE, (320ull << 32) | 240}});
    const GuestAddr sub2 = type({{MF_MT_MAJOR_TYPE, MFMediaType_Video}, {MF_MT_SUBTYPE, mft::MFVideoFormat_YUY2}}, {{MF_MT_FRAME_SIZE, qcif}});
    const GuestAddr major = type({{MF_MT_MAJOR_TYPE, MFMediaType_Video}});
    const GuestAddr extra = type({{MF_MT_MAJOR_TYPE, MFMediaType_Video}, {MF_MT_SUBTYPE, MFVideoFormat_NV12}}, {{MF_MT_FRAME_SIZE, qcif}},
                                 {{MF_MT_ALL_SAMPLES_INDEPENDENT, 1}});
    const GuestAddr audio = type({{MF_MT_MAJOR_TYPE, MFMediaType_Audio}, {MF_MT_SUBTYPE, MFAudioFormat_PCM}});
    supported("the current object", v);
    supported("an equal copy", copy);
    supported("NV12 320x240", other);
    supported("YUY2 176x144", sub2);
    supported("major only", major);
    supported("NV12 176x144 + ALL_SAMPLES_INDEPENDENT", extra);
    supported("audio PCM", audio);
    {
        const u32 r = hr(MfIface::MediaTypeHandler, h, IsSup, {0, 0});
        if (pending_av()) {
            clear_pending();
            put("sth IsMediaTypeSupported(NULL) typed: exception c0000005");
        } else {
            row("sth IsMediaTypeSupported(NULL) typed", r);
        }
    }
    row("sth SetCurrentMediaType audio", hr(MfIface::MediaTypeHandler, h, SetCur, {audio}));
    state("audio", audio);
    row("sth SetCurrentMediaType major only", hr(MfIface::MediaTypeHandler, h, SetCur, {major}));
    state("major only", major);
    const GuestAddr none = type({});
    row("sth SetCurrentMediaType no major", hr(MfIface::MediaTypeHandler, h, SetCur, {none}));
    state("no major", none);
    for (GuestAddr t : {none, v, copy, other, sub2, audio, major, extra}) (void)mgr.table().release(marshaler, t);
    rowv("sth Release", S_OK_HR, mgr.table().release(marshaler, h));
    std::vector<std::string> want;
    for (const auto& l : rec.section("Simple type handler")) want.push_back(l);
    compare(want);
}

TEST_P(MfM6SmallExportsTest, TableRefusalsAsRecorded) {
    // The live tables keep their refusal while the gate is off: each export of the
    // recorded "table refusal" rows, called with zero arguments, gives the
    // table's E_NOTIMPL. Windows' value is printed next to it for the M7
    // review.
    DllExports mf = create_mf_thunks(&mgr);
    DllExports evr = create_evr_thunks();
    usize checked = 0;
    for (const auto& l : rec.section("Small exports")) {
        if (l.rfind("table refusal ", 0) != 0) continue;
        const usize bang = l.find('!');
        const usize paren = l.find("(zeros)");
        ASSERT_NE(bang, std::string::npos);
        const std::string dll = l.substr(14, bang - 14);
        const std::string name = l.substr(bang + 1, paren - bang - 1);
        DllExports& table = dll == "evr.dll" ? evr : mf;
        const ExportEntry* e = nullptr;
        for (const auto& x : table.entries)
            if (x.name == name) e = &x;
        ASSERT_NE(e, nullptr) << l;
        place_args_on(cpu, std::vector<u64>(8, 0));
        e->handler(marshaler);
        const u32 got = static_cast<u32>(cpu.gpr.rax);
        EXPECT_EQ(got, E_NOTIMPL_HR) << l;
        std::printf("[ M6 table refusal ] %s!%s Vitreo %08x, Windows %s\n", dll.c_str(), name.c_str(), got,
                    l.substr(paren + 7).c_str());
        ++checked;
    }
    EXPECT_EQ(checked, 53u);
}

INSTANTIATE_TEST_SUITE_P(, MfM6SmallExportsTest, ::testing::Bool(), bits_name);

}  // namespace
