// SPDX-License-Identifier: LGPL-2.1-only
//
// MFCreatePropertiesFromMediaType's Windows.Media.MediaProperties objects and
// MFCreateMediaTypeFromProperties, through the gate-on mfplat table and the
// objects' vtables. Each test runs the matching section of
// tools/oracle_probe/mf_m7_winrt_probe.cpp against Vitreo, printing the same rows,
// and compares them with tests/oracle_data/mf_m7_winrt*_probe{64,32}.expected line
// by line. Values Windows' combase PropertyValue makes (the probe's
// IPropertyValueStatics) are fake guest objects here with the conversions the
// recordings show.
#include "mf_m7_live_fixture.hpp"

#include "mf_oracle_replay.hpp"

#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_combase_strings.hpp"
#include "winapi/media/mfplat/mf_media_properties.hpp"
#include "winapi/com/combase/combase.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/heap/heap.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"

#include <array>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

std::string fmt(const char* f, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}
std::string gs(const MfGuid& x) {
    return fmt("{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", x.data1, x.data2, x.data3, x.data4[0], x.data4[1],
               x.data4[2], x.data4[3], x.data4[4], x.data4[5], x.data4[6], x.data4[7]);
}
std::string narrow(const std::u16string& s) {
    std::string o;
    for (char16_t c : s) o += c < 128 ? static_cast<char>(c) : '?';
    return o;
}
MfGuid parse(const std::string& s) {
    unsigned a, b, c, d[8];
    std::sscanf(s.c_str(), "{%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x}", &a, &b, &c, &d[0], &d[1], &d[2], &d[3], &d[4],
                &d[5], &d[6], &d[7]);
    return mf_guid(a, static_cast<u16>(b), static_cast<u16>(c), static_cast<u8>(d[0]), static_cast<u8>(d[1]),
                   static_cast<u8>(d[2]), static_cast<u8>(d[3]), static_cast<u8>(d[4]), static_cast<u8>(d[5]),
                   static_cast<u8>(d[6]), static_cast<u8>(d[7]));
}
MfGuid cg(u32 n) { return mf_guid(0x7a1c0700u + n, 0x4444, 0x4d4d, 1, 2, 3, 4, 5, 6, 7, 8); }

constexpr MfGuid kMajor = mf_guid(0x48eba18e, 0xf8c9, 0x4687, 0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f);
constexpr MfGuid kSub = mf_guid(0xf7e34c9a, 0x42e8, 0x4714, 0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5);
constexpr MfGuid kInterlace = mf_guid(0xe2724bb8, 0xe676, 0x4806, 0xb4, 0xb2, 0xa8, 0xd6, 0xef, 0xb4, 0x4c, 0xcd);
constexpr MfGuid kFrameSize = mf_guid(0x1652c33d, 0xd6b2, 0x4012, 0xb8, 0x34, 0x72, 0x03, 0x08, 0x49, 0xa3, 0x7d);
constexpr MfGuid kFrameRate = mf_guid(0xc459a2e8, 0x3d2c, 0x4e44, 0xb1, 0x32, 0xfe, 0xe5, 0x15, 0x6c, 0x7b, 0xb0);
constexpr MfGuid kPar = mf_guid(0xc6376a1e, 0x8d0a, 0x4027, 0xbe, 0x45, 0x6d, 0x9a, 0x0a, 0xd3, 0x9b, 0xb6);
constexpr MfGuid kAvgBitrate = mf_guid(0x20332624, 0xfb0d, 0x4d9e, 0xbd, 0x0d, 0xcb, 0xf6, 0x78, 0x6c, 0x10, 0x2e);
constexpr MfGuid kStride = mf_guid(0x644b4e48, 0x1e02, 0x4516, 0xb0, 0xeb, 0xc0, 0x1c, 0xa9, 0xd4, 0x9a, 0xc6);
constexpr MfGuid kProfile = mf_guid(0xad76a80b, 0x2d5c, 0x4e0b, 0xb3, 0x75, 0x64, 0xe5, 0x20, 0x13, 0x70, 0x36);
constexpr MfGuid kLevel = mf_guid(0x96f66574, 0x11c5, 0x4015, 0x86, 0x66, 0xbf, 0xf5, 0x16, 0x43, 0x6d, 0xa7);
constexpr MfGuid kSeqHeader = mf_guid(0x3c036de7, 0x3ad0, 0x4c9e, 0x92, 0x16, 0xee, 0x6d, 0x6a, 0xc2, 0x1c, 0xb3);
constexpr MfGuid kRotation = mf_guid(0xc380465d, 0x2271, 0x428c, 0x9b, 0x83, 0xec, 0xea, 0x3b, 0x4a, 0x85, 0xc1);
constexpr MfGuid kChannels = mf_guid(0x37e48bf5, 0x645e, 0x4c5b, 0x89, 0xde, 0xad, 0xa9, 0xe2, 0x9b, 0x69, 0x6a);
constexpr MfGuid kRate = mf_guid(0x5faeeae7, 0x0290, 0x4c31, 0x9e, 0x8a, 0xc5, 0x34, 0xf6, 0x8d, 0x9d, 0xba);
constexpr MfGuid kBits = mf_guid(0xf2deb57f, 0x40fa, 0x4764, 0xaa, 0x33, 0xed, 0x4f, 0x2d, 0x1f, 0xf6, 0x69);
constexpr MfGuid kBlockAlign = mf_guid(0x322de230, 0x9eeb, 0x43bd, 0xab, 0x7a, 0xff, 0x41, 0x22, 0x51, 0x54, 0x1d);
constexpr MfGuid kAvgBytes = mf_guid(0x1aab75c8, 0xcfef, 0x451c, 0xab, 0x95, 0xac, 0x03, 0x4b, 0x8e, 0x17, 0x31);
constexpr MfGuid kIndependent = mf_guid(0xc9173739, 0x5e56, 0x461c, 0xb7, 0x13, 0x46, 0xfb, 0x99, 0x5c, 0xb9, 0x5f);
constexpr MfGuid kAacPayload = mf_guid(0xbfbabe79, 0x7434, 0x4d1c, 0x94, 0xf0, 0x72, 0xa3, 0xb9, 0xe1, 0x71, 0x88);
constexpr MfGuid kUserData = mf_guid(0xb6bc765f, 0x4c3b, 0x40a4, 0xbd, 0x51, 0x25, 0x35, 0xb6, 0x6f, 0xe0, 0x9d);
constexpr MfGuid fourcc(u32 f) { return mf_guid(f, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71); }
constexpr MfGuid kVideo = mf_guid(0x73646976, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
constexpr MfGuid kAudio = mf_guid(0x73647561, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
constexpr MfGuid kImage = mf_guid(0x72178c23, 0xe45b, 0x11d5, 0xbc, 0x2a, 0x00, 0xb0, 0xd0, 0xf3, 0xf4, 0xab);
constexpr MfGuid kBinary = mf_guid(0x72178c25, 0xe45b, 0x11d5, 0xbc, 0x2a, 0x00, 0xb0, 0xd0, 0xf3, 0xf4, 0xab);
constexpr MfGuid kStream = mf_guid(0xe436eb83, 0x524f, 0x11ce, 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70);
constexpr MfGuid kMetadata = mf_guid(0x2c8fa20c, 0x82bb, 0x4782, 0x90, 0xa0, 0x98, 0xa2, 0xa5, 0xbd, 0x8e, 0xf8);
constexpr MfGuid kSami = mf_guid(0xe69669a0, 0x3dcd, 0x40cb, 0x9e, 0x2e, 0x37, 0x08, 0x38, 0x7c, 0x06, 0x16);
constexpr MfGuid kJpeg = mf_guid(0x19e4a5aa, 0x5662, 0x4fc5, 0xa0, 0xc0, 0x17, 0x58, 0x02, 0x8e, 0x10, 0x57);
constexpr MfGuid kMpeg4Container = mf_guid(0xdc6cd05d, 0xb9d0, 0x40ef, 0xbd, 0x35, 0xfa, 0x62, 0x2c, 0x1a, 0xb2, 0x8a);

// Windows.Foundation.PropertyType.
enum Pt : u32 { kEmpty = 0, kUInt8 = 1, kInt16 = 2, kUInt16 = 3, kInt32 = 4, kUInt32 = 5, kInt64 = 6, kUInt64 = 7,
                kSingle = 8, kDouble = 9, kChar16 = 10, kBoolean = 11, kString = 12, kInspectable = 13,
                kDateTime = 14, kTimeSpan = 15, kGuid = 16, kPoint = 17, kSize = 18, kRect = 19, kUInt8Array = 1025,
                kInt32Array = 1028, kStringArray = 1036 };

/// A value made by combase's PropertyValue statics, as the probe creates them.
struct FakeValue {
    u32 type{kEmpty};
    long double num{0};  ///< numeric scalars
    bool exact64{false}; ///< a 64-bit integer kept exactly in `bits` (long double is a double on arm64)
    u64 bits{0};
    MfGuid g{};
    std::u16string s;
    std::vector<u8> bytes;
    std::string cls;     ///< GetRuntimeClassName
};

class MfM7MediaProperties : public MfM7LiveFixture {
protected:
    void SetUp() override {
        MfM7LiveFixture::SetUp();
        load_modules(true);
        auto& s = mgr.runtime().services;
        s.create_hstring = [this](Marshaler& m, std::u16string_view t, GuestAddr& out) -> u32 {
            out = 0;
            if (t.empty()) return 0;
            const GuestAddr p = alloc(16 + 2 * t.size() + 2);
            (void)m.write_u32(p, static_cast<u32>(t.size()));
            for (usize i = 0; i < t.size(); ++i) (void)m.write_u16(p + 8 + 2 * i, t[i]);
            hstrings.insert(p);
            out = p;
            return 0;
        };
        s.read_hstring = [this](Marshaler& m, GuestAddr h) -> std::optional<std::u16string> {
            if (h == 0) return std::u16string{};
            if (!hstrings.count(h)) return std::nullopt;
            const u32 n = m.read_u32(h).value_or(0);
            std::u16string o(n, u'\0');
            for (u32 i = 0; i < n; ++i) o[i] = static_cast<char16_t>(m.read_u16(h + 8 + 2 * i).value_or(0));
            return o;
        };
        s.delete_hstring = [this](Marshaler&, GuestAddr h) { hstrings.erase(h); };
        // The IIDs the probe asks for, as it printed them.
        for (const auto& l : Recording::load("mf_m7_winrt_probe", 64).section("M7 winrt properties")) {
            if (l.rfind("iid ", 0) != 0) continue;
            const usize sp = l.rfind(' ');
            iids.push_back({l.substr(4, sp - 4), parse(l.substr(sp + 1))});
        }
        ASSERT_EQ(iids.size(), 25u);
        baseline_objects = mgr.live_object_count();
    }
    MfRuntime& rt() { return mgr.runtime(); }
    MfGuid iid(const std::string& name) {
        for (auto& e : iids)
            if (e.first == name) return e.second;
        ADD_FAILURE() << "no iid " << name;
        return {};
    }

    // ---- guest calls ----
    u32 vcall(GuestAddr o, u32 slot, std::vector<u64> a = {}) {
        a.insert(a.begin(), o);
        return rt().call(marshaler, o, slot, a.data(), a.size());
    }
    void push_guid(std::vector<u64>& a, const MfGuid& g) {
        if (is64) {
            a.push_back(put_guid(g));
            return;
        }
        u32 d[4];
        std::memcpy(d, &g, 16);
        for (u32 x : d) a.push_back(x);
    }
    GuestAddr qi_ptr(GuestAddr o, const MfGuid& g, u32* hr_out = nullptr) {
        const GuestAddr r = put_guid(g), out = alloc(8);
        (void)marshaler.write_ptr(out, 0);
        const u32 h = rt().query(marshaler, o, r, out);
        if (hr_out) *hr_out = h;
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    u32 rel(GuestAddr o) { return o ? rt().release(marshaler, o) : 0; }
    std::string hs(GuestAddr h) {
        auto t = rt().services.read_hstring(marshaler, h);
        return t ? narrow(*t) : std::string("<bad hstring>");
    }
    GuestAddr mk(const std::u16string& t) {
        GuestAddr h = 0;
        (void)rt().services.create_hstring(marshaler, t, h);
        return h;
    }
    /// HRESULT + one out pointer of a method taking (this, out).
    std::pair<u32, GuestAddr> get_ptr(GuestAddr o, u32 slot, std::vector<u64> pre = {}) {
        const GuestAddr out = alloc(8);
        (void)marshaler.write_ptr(out, 0);
        pre.push_back(out);
        const u32 h = vcall(o, slot, pre);
        return {h, static_cast<GuestAddr>(rd_ptr(out))};
    }
    std::pair<u32, u32> get_u32(GuestAddr o, u32 slot, u32 init = 0) {
        const GuestAddr out = alloc(8);
        (void)memory.write_u32(out, init);
        const u32 h = vcall(o, slot, {out});
        return {h, rd32(out)};
    }
    std::pair<u32, u64> get_u64(GuestAddr o, u32 slot, u64 init = 0) {
        const GuestAddr out = alloc(8);
        (void)memory.write_u64(out, init);
        const u32 h = vcall(o, slot, {out});
        return {h, rd64(out)};
    }
    std::pair<u32, u8> get_u8(GuestAddr o, u32 slot, u8 init) {
        const GuestAddr out = alloc(8);
        (void)memory.write_u8(out, init);
        const u32 h = vcall(o, slot, {out});
        return {h, memory.read_u8(out).value()};
    }
    std::pair<u32, std::string> get_hs(GuestAddr o, u32 slot) {
        auto [h, s] = get_ptr(o, slot);
        return {h, hs(s)};
    }

    // ---- media types ----
    GuestAddr make_type(const MfGuid& major, const MfGuid& sub) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(call32("mfplat.dll", "MFCreateMediaType", {out}), 0u);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
        if (major != MfGuid{}) attrs(t)->set_guid(marshaler, kMajor, major);
        if (sub != MfGuid{}) attrs(t)->set_guid(marshaler, kSub, sub);
        return t;
    }
    MfAttributeStore* attrs(GuestAddr t) {
        auto o = mgr.table().find_as<MfMediaTypeObject>(t);
        EXPECT_TRUE(o);
        return o ? &o->attrs : nullptr;
    }
    void set_item(GuestAddr t, MfAttributeStore::Item it) { attrs(t)->set(marshaler, std::move(it)); }
    void set_double(GuestAddr t, const MfGuid& k, double d) {
        MfAttributeStore::Item it;
        it.key = k;
        it.vt = kVtR8;
        it.dbl = d;
        set_item(t, it);
    }
    void set_string(GuestAddr t, const MfGuid& k, const std::u16string& s) {
        MfAttributeStore::Item it;
        it.key = k;
        it.vt = kVtLpwstr;
        it.str = s;
        set_item(t, it);
    }
    void dump_attrs(const std::string& tag, GuestAddr t) {
        const auto items = attrs(t)->items();
        out.push_back(fmt("%s attrs %zu", tag.c_str(), items.size()));
        for (const auto& it : items) {
            std::string l = fmt("%s  %s vt %u", tag.c_str(), gs(it.key).c_str(), it.vt);
            if (it.vt == kVtUi4) l += fmt(" %u", it.u32v);
            else if (it.vt == kVtUi8) l += fmt(" 0x%llx", static_cast<unsigned long long>(it.u64v));
            else if (it.vt == kVtR8) l += fmt(" %.17g", it.dbl);
            else if (it.vt == kVtClsid) l += " " + gs(it.guid);
            else if (it.vt == kVtLpwstr) l += " \"" + narrow(it.str) + "\"";
            else if (it.vt == kVtBlob) {
                l += fmt(" [%zu]", it.blob.size());
                for (usize j = 0; j < it.blob.size() && j < 64; ++j) l += fmt(" %02x", it.blob[j]);
            }
            out.push_back(l);
        }
    }
    GuestAddr p2t(GuestAddr t, const MfGuid& g, u32* hr = nullptr) {
        const GuestAddr o = alloc(8);
        (void)marshaler.write_ptr(o, 1);
        const u32 h = call32("mfplat.dll", "MFCreatePropertiesFromMediaType", {t, put_guid(g), o});
        if (hr) *hr = h;
        return static_cast<GuestAddr>(rd_ptr(o));
    }
    std::pair<u32, GuestAddr> t2p(GuestAddr u) {
        const GuestAddr o = out_ptr();
        const u32 h = call32("mfplat.dll", "MFCreateMediaTypeFromProperties", {u, o});
        return {h, static_cast<GuestAddr>(rd_ptr(o))};
    }

    // ---- fake combase values ----
    GuestAddr fake_value(FakeValue v) {
        const GuestAddr at = make_fake({iid("IInspectable"), pv_iid()});
        auto sv = std::make_shared<FakeValue>(std::move(v));
        FakeGuestObject& f = fake(at);
        f.slots[4] = [this, sv](Marshaler& m, const u64* a, usize) -> u32 {
            GuestAddr h = mk(std::u16string(sv->cls.begin(), sv->cls.end()));
            return m.write_ptr(static_cast<GuestAddr>(a[1]), h).is_ok() ? 0 : E_POINTER_HR;
        };
        for (u32 slot = 6; slot <= 44; ++slot)
            f.slots[slot] = [this, sv, slot](Marshaler& m, const u64* a, usize) -> u32 { return fake_pv(m, *sv, slot, a); };
        return at;
    }
    static MfGuid pv_iid() { return mf_guid(0x4bd682dd, 0x7554, 0x40e9, 0x9a, 0x9b, 0x82, 0x65, 0x4e, 0xde, 0x7e, 0x62); }
    /// IPropertyValue on a fake: lossless numeric conversions or
    /// DISP_E_OVERFLOW, else TYPE_E_TYPEMISMATCH, outs zeroed on failure.
    u32 fake_pv(Marshaler& m, const FakeValue& v, u32 slot, const u64* a) {
        const GuestAddr p = static_cast<GuestAddr>(a[1]);
        const bool numeric = v.type >= kUInt8 && v.type <= kDouble;
        auto integer = [&](usize bytes, bool sgn) -> u32 {
            (void)m.memory().write_bytes(p, std::array<u8, 8>{}.data(), bytes);
            if (!numeric) return 0x80028CA0u;
            const long double lo = sgn ? -std::ldexp(1.0L, static_cast<int>(bytes * 8 - 1)) : 0.0L;
            const long double hi = sgn ? std::ldexp(1.0L, static_cast<int>(bytes * 8 - 1)) : std::ldexp(1.0L, static_cast<int>(bytes * 8));
            if (v.exact64) {
                // UInt64 / Int64 sources: range-checked on the integer itself.
                const bool neg = v.type == kInt64 && static_cast<i64>(v.bits) < 0;
                if (neg && !sgn) return 0x8002000Au;
                if (!neg) {
                    const u64 max = sgn ? (u64{1} << (bytes * 8 - 1)) - 1 : (bytes == 8 ? ~u64{0} : (u64{1} << (bytes * 8)) - 1);
                    if (v.bits > max) return 0x8002000Au;
                } else if (bytes < 8 && static_cast<i64>(v.bits) < -static_cast<i64>(u64{1} << (bytes * 8 - 1))) {
                    return 0x8002000Au;
                }
                (void)m.memory().write_bytes(p, reinterpret_cast<const u8*>(&v.bits), bytes);
                return 0;
            }
            if (v.num != std::trunc(v.num) || v.num < lo || v.num >= hi) return 0x8002000Au;
            const u64 bits = sgn ? static_cast<u64>(static_cast<i64>(v.num)) : static_cast<u64>(v.num);
            (void)m.memory().write_bytes(p, reinterpret_cast<const u8*>(&bits), bytes);
            return 0;
        };
        switch (slot) {
            case 6: (void)m.write_u32(p, v.type); return 0;
            case 7: (void)m.write_u8(p, numeric ? 1 : 0); return 0;
            case 8: return integer(1, false);
            case 9: return integer(2, true);
            case 10: return integer(2, false);
            case 11: return integer(4, true);
            case 12: return integer(4, false);
            case 13: return integer(8, true);
            case 14: return integer(8, false);
            case 15: {
                (void)m.write_u32(p, 0);
                if (!numeric) return 0x80028CA0u;
                const float f = static_cast<float>(v.num);
                if (static_cast<long double>(f) != v.num) return 0x8002000Au;
                (void)m.write_struct<float>(p, f);
                return 0;
            }
            case 16: {
                (void)m.write_u64(p, 0);
                if (!numeric) return 0x80028CA0u;
                const double d = static_cast<double>(v.num);
                if (static_cast<long double>(d) != v.num) return 0x8002000Au;
                (void)m.write_struct<double>(p, d);
                return 0;
            }
            case 18:
                (void)m.write_u8(p, 0);
                if (v.type != kBoolean) return 0x80028CA0u;
                (void)m.write_u8(p, v.num != 0 ? 1 : 0);
                return 0;
            case 19:
                if (v.type != kString) {
                    (void)m.write_ptr(p, 0);
                    return 0x80028CA0u;
                }
                return m.write_ptr(p, mk(v.s)).is_ok() ? 0 : E_POINTER_HR;
            case 20:
                if (v.type != kGuid) {
                    (void)MfAttributeStore::write_guid(m, p, MfGuid{});
                    return 0x80028CA0u;
                }
                (void)MfAttributeStore::write_guid(m, p, v.g);
                return 0;
            case 22:
                if (v.type != kTimeSpan) {
                    (void)m.write_u64(p, 0);
                    return 0x80028CA0u;
                }
                (void)m.write_u64(p, static_cast<u64>(v.num));
                return 0;
            case 26: {
                const GuestAddr d = static_cast<GuestAddr>(a[2]);
                (void)m.write_u32(p, 0);
                (void)m.write_ptr(d, 0);
                if (v.type != kUInt8Array) return 0x80028CA0u;
                GuestAddr buf = 0;
                if (!v.bytes.empty()) {
                    buf = rt().task_alloc(v.bytes.size());
                    (void)m.memory().write_bytes(buf, v.bytes.data(), v.bytes.size());
                }
                (void)m.write_u32(p, static_cast<u32>(v.bytes.size()));
                (void)m.write_ptr(d, buf);
                return 0;
            }
            default:
                if (slot >= 27) {
                    (void)m.write_u32(p, 0);
                    (void)m.write_ptr(static_cast<GuestAddr>(a[2]), 0);
                }
                return 0x80028CA0u;
        }
    }
    FakeValue fv64(u32 type, u64 bits, const char* cls) {
        FakeValue v = fv(type, static_cast<long double>(bits), cls);
        v.exact64 = true;
        v.bits = bits;
        return v;
    }
    FakeValue fv(u32 type, long double num, const char* cls) {
        FakeValue v;
        v.type = type;
        v.num = num;
        v.cls = cls;
        return v;
    }
    void map_insert(GuestAddr map, const MfGuid& k, GuestAddr v, u32* hr = nullptr, u8* rep = nullptr) {
        std::vector<u64> a;
        push_guid(a, k);
        const GuestAddr r = alloc(8);
        (void)memory.write_u8(r, 9);
        a.push_back(v);
        a.push_back(r);
        const u32 h = vcall(map, 10, a);
        if (hr) *hr = h;
        if (rep) *rep = memory.read_u8(r).value();
    }
    std::pair<u32, GuestAddr> map_lookup(GuestAddr map, const MfGuid& k) {
        std::vector<u64> a;
        push_guid(a, k);
        return get_ptr(map, 6, a);
    }
    u32 map_remove(GuestAddr map, const MfGuid& k) {
        std::vector<u64> a;
        push_guid(a, k);
        return vcall(map, 11, a);
    }


    // ---- the parameterless objects (RoActivateInstance in the probe) ----
    /// The class's activation factory as @p riid (RoGetActivationFactory).
    virtual GuestAddr factory(const std::string& cls, const MfGuid& riid, u32* hr_out = nullptr) {
        const GuestAddr o = out_ptr();
        auto hr = mf_get_media_properties_factory(mgr, marshaler, std::u16string(cls.begin(), cls.end()),
                                                  put_guid(riid), o);
        if (hr_out) *hr_out = hr.value_or(0x80040154u);
        return hr && *hr == 0 ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
    }
    /// RoActivateInstance: the factory's IActivationFactory::ActivateInstance.
    GuestAddr activate(const std::string& kind) {
        const std::string cls = "Windows.Media.MediaProperties." +
                                std::string(kind == "video" ? "Video" : kind == "audio" ? "Audio" : kind == "image" ? "Image"
                                            : kind == "container" ? "Container" : "TimedMetadata") +
                                "EncodingProperties";
        const GuestAddr f = factory(cls, MfObjectTable::iid(MfIface::ActivationFactory));
        EXPECT_NE(f, 0u) << cls;
        const GuestAddr o = out_ptr();
        EXPECT_EQ(vcall(f, 6, {o}), 0u);
        (void)rel(f);
        return static_cast<GuestAddr>(rd_ptr(o));
    }
    GuestAddr props_map(GuestAddr o, GuestAddr* mep_out = nullptr) {
        const GuestAddr mep = qi_ptr(o, iid("IMediaEncodingProperties"));
        const GuestAddr map = get_ptr(mep, 6).second;
        if (mep_out) *mep_out = mep; else (void)rel(mep);
        return map;
    }
    std::string subtype_of(GuestAddr mep) {
        const GuestAddr o = alloc(8);
        (void)marshaler.write_ptr(o, 1);
        const u32 h = vcall(mep, 9, {o});
        const GuestAddr s = static_cast<GuestAddr>(rd_ptr(o));
        return fmt("%08x %s", h, s == 1 ? "untouched" : ("\"" + hs(s) + "\"").c_str());
    }
    std::string guid_at(GuestAddr map, const MfGuid& k) {
        auto [h, v] = map_lookup(map, k);
        if (h != 0 || !v) return "-";
        const GuestAddr pv = qi_ptr(v, pv_iid());
        std::string r = "-";
        if (pv) {
            const GuestAddr o = alloc(16);
            if (vcall(pv, 20, {o}) == 0) {
                MfGuid g{};
                (void)MfAttributeStore::read_guid(marshaler, o, g);
                r = gs(g);
            }
            (void)rel(pv);
        }
        (void)rel(v);
        return r;
    }


    // ---- more probe printing ----
    void map_keys(const std::string& tag, GuestAddr map) {
        const GuestAddr it = qi_ptr(map, MfObjectTable::iid(MfIface::WinrtIterable));
        const GuestAddr cur = get_ptr(it, 6).second;
        std::string l = tag + " keys:";
        while (get_u8(cur, 7, 0).second) {
            const GuestAddr kv = get_ptr(cur, 6).second;
            const GuestAddr ko = alloc(16);
            (void)vcall(kv, 6, {ko});
            MfGuid k{};
            (void)MfAttributeStore::read_guid(marshaler, ko, k);
            l += " " + gs(k);
            (void)rel(kv);
            (void)get_u8(cur, 8, 0);
        }
        out.push_back(l);
        (void)rel(cur);
        (void)rel(it);
    }
    void dump_map(const std::string& tag, GuestAddr map) {
        const GuestAddr it = qi_ptr(map, MfObjectTable::iid(MfIface::WinrtIterable));
        const GuestAddr cur = get_ptr(it, 6).second;
        int idx = 0;
        while (get_u8(cur, 7, 0).second) {
            const GuestAddr kv = get_ptr(cur, 6).second;
            const GuestAddr ko = alloc(16);
            (void)vcall(kv, 6, {ko});
            MfGuid k{};
            (void)MfAttributeStore::read_guid(marshaler, ko, k);
            const GuestAddr v = get_ptr(kv, 7).second;
            value_row(fmt("%s  [%d] %s", tag.c_str(), idx++, gs(k).c_str()), v);
            (void)rel(v);
            (void)rel(kv);
            (void)get_u8(cur, 8, 0);
        }
        (void)rel(cur);
        (void)rel(it);
    }
    /// The probe's ident(): class, GetIids and the QI rows of the collection interfaces.
    void ident(const std::string& tag, GuestAddr u) {
        const GuestAddr i = qi_ptr(u, iid("IInspectable"));
        if (!i) {
            out.push_back(tag + " not inspectable");
            return;
        }
        const std::string cn = get_hs(i, 4).second;
        const GuestAddr n = alloc(8), arr = alloc(8);
        (void)vcall(i, 3, {n, arr});
        std::string l = fmt("%s class %s iids %u", tag.c_str(), cn.c_str(), rd32(n));
        for (u32 k = 0; k < rd32(n); ++k) {
            MfGuid g{};
            (void)MfAttributeStore::read_guid(marshaler, static_cast<GuestAddr>(rd_ptr(arr)) + 16 * k, g);
            l += " " + gs(g);
        }
        out.push_back(l);
        const std::pair<const char*, MfGuid> q[] = {
            {"IAgileObject", iid("IAgileObject")}, {"IMarshal", iid("IMarshal")},
            {"IWeakReferenceSource", iid("IWeakReferenceSource")}, {"IMap", iid("IMediaPropertySet(IMap)")},
            {"IMapView", MfObjectTable::iid(MfIface::WinrtMapView)}, {"IIterable", MfObjectTable::iid(MfIface::WinrtIterable)},
            {"IIterator", MfObjectTable::iid(MfIface::WinrtIterator)}, {"IKeyValuePair", MfObjectTable::iid(MfIface::WinrtKeyValuePair)},
            {"IPropertyValue", pv_iid()},
            {"IReference<UInt32>", mf_guid(0x513ef3af, 0xe784, 0x5325, 0xa9, 0x1e, 0x97, 0xc2, 0xb8, 0x11, 0x1c, 0xf3)},
            {"IReference<UInt64>", mf_guid(0x6755e376, 0x53bb, 0x568b, 0xa1, 0x1d, 0x17, 0x23, 0x98, 0x68, 0x30, 0x9e)},
            {"IReference<Double>", mf_guid(0x2f2d6c29, 0x5473, 0x5f3e, 0x92, 0xe7, 0x96, 0x57, 0x2b, 0xb9, 0x90, 0xe2)},
            {"IReference<Guid>", mf_guid(0x7d50f649, 0x632c, 0x51f9, 0x84, 0x9a, 0xee, 0x49, 0x42, 0x89, 0x33, 0xea)},
            {"IMediaRatio", MfObjectTable::iid(MfIface::MediaRatio)}, {"IStringable", iid("IStringable")},
        };
        for (const auto& [name, g] : q) {
            u32 h = 0;
            const GuestAddr p = qi_ptr(u, g, &h);
            out.push_back(fmt("%s QI %s -> %08x", tag.c_str(), name, h));
            (void)rel(p);
        }
        (void)rel(i);
    }
    /// The probe's conv_rows(): every IPropertyValue getter of @p v.
    void conv_rows(const std::string& tag, GuestAddr v) {
        const GuestAddr pv = qi_ptr(v, pv_iid());
        if (!pv) {
            out.push_back(tag + " no IPropertyValue");
            return;
        }
        const u32 t = get_u32(pv, 6).second;
        const u8 num = get_u8(pv, 7, 9).second;
        out.push_back(fmt("%s type %d numeric %d", tag.c_str(), static_cast<int>(t), num));
        const char* tg = tag.c_str();
        { auto r = get_u8(pv, 8, 0xcc); out.push_back(fmt("%s GetUInt8 %08x %u", tg, r.first, r.second)); }
        { auto r = get_u32(pv, 9, 0x7ccc); out.push_back(fmt("%s GetInt16 %08x %d", tg, r.first, static_cast<i16>(r.second))); }
        { auto r = get_u32(pv, 10, 0xcccc); out.push_back(fmt("%s GetUInt16 %08x %u", tg, r.first, static_cast<u16>(r.second))); }
        { auto r = get_u32(pv, 11, 0x7ccccccc); out.push_back(fmt("%s GetInt32 %08x %d", tg, r.first, static_cast<i32>(r.second))); }
        { auto r = get_u32(pv, 12, 0xcccccccc); out.push_back(fmt("%s GetUInt32 %08x %u", tg, r.first, r.second)); }
        { auto r = get_u64(pv, 13, 0x7ccc); out.push_back(fmt("%s GetInt64 %08x %lld", tg, r.first, static_cast<long long>(r.second))); }
        { auto r = get_u64(pv, 14, 0xcccc); out.push_back(fmt("%s GetUInt64 %08x %llu", tg, r.first, static_cast<unsigned long long>(r.second))); }
        {
            float f0 = 9.25f;
            u32 b0;
            std::memcpy(&b0, &f0, 4);
            auto r = get_u32(pv, 15, b0);
            float f;
            std::memcpy(&f, &r.second, 4);
            out.push_back(fmt("%s GetSingle %08x %.9g", tg, r.first, f));
        }
        {
            double d0 = 9.25;
            u64 b0;
            std::memcpy(&b0, &d0, 8);
            auto r = get_u64(pv, 16, b0);
            double d;
            std::memcpy(&d, &r.second, 8);
            out.push_back(fmt("%s GetDouble %08x %.17g", tg, r.first, d));
        }
        { auto r = get_u32(pv, 17, 0xcc); out.push_back(fmt("%s GetChar16 %08x %u", tg, r.first, static_cast<u16>(r.second))); }
        { auto r = get_u8(pv, 18, 9); out.push_back(fmt("%s GetBoolean %08x %d", tg, r.first, r.second)); }
        {
            const GuestAddr o = alloc(8);
            (void)marshaler.write_ptr(o, 1);
            const u32 h = vcall(pv, 19, {o});
            const GuestAddr x = static_cast<GuestAddr>(rd_ptr(o));
            out.push_back(fmt("%s GetString %08x %s", tg, h, x == 1 ? "untouched" : x ? ("\"" + hs(x) + "\"").c_str() : "null"));
        }
        {
            const GuestAddr o = alloc(16);
            (void)MfAttributeStore::write_guid(marshaler, o, mf_guid(0xcccccccc, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0));
            const u32 h = vcall(pv, 20, {o});
            MfGuid g{};
            (void)MfAttributeStore::read_guid(marshaler, o, g);
            out.push_back(fmt("%s GetGuid %08x %s", tg, h, gs(g).c_str()));
        }
        { auto r = get_u64(pv, 21, 7); out.push_back(fmt("%s GetDateTime %08x %lld", tg, r.first, static_cast<long long>(r.second))); }
        { auto r = get_u64(pv, 22, 7); out.push_back(fmt("%s GetTimeSpan %08x %lld", tg, r.first, static_cast<long long>(r.second))); }
        const char* geo[] = {"GetPoint", "GetSize", "GetRect"};
        for (u32 k = 0; k < 3; ++k) {
            const GuestAddr o = alloc(16);
            out.push_back(fmt("%s %s %08x", tg, geo[k], vcall(pv, 23 + k, {o})));
        }
        {
            const GuestAddr n = alloc(8), d = alloc(8);
            (void)memory.write_u32(n, 7);
            (void)marshaler.write_ptr(d, 1);
            const u32 h = vcall(pv, 26, {n, d});
            const GuestAddr p = static_cast<GuestAddr>(rd_ptr(d));
            std::string l = fmt("%s GetUInt8Array %08x %u %s", tg, h, rd32(n), p == 1 ? "untouched" : p ? "set" : "null");
            if (p && p != 1)
                for (u32 i = 0; i < rd32(n); ++i) l += fmt(" %02x", memory.read_u8(p + i).value());
            out.push_back(l);
        }
        const std::pair<const char*, u32> arrays[] = {{"GetInt32Array", 29}, {"GetStringArray", 37},
                                                      {"GetInspectableArray", 38}, {"GetGuidArray", 39}};
        for (const auto& [name, slot] : arrays) {
            const GuestAddr n = alloc(8), d = alloc(8);
            (void)memory.write_u32(n, 7);
            (void)marshaler.write_ptr(d, 1);
            const u32 h = vcall(pv, slot, {n, d});
            out.push_back(fmt("%s %s %08x %u", tg, name, h, rd32(n)));
        }
        (void)rel(pv);
    }

    // ---- the probe's printing ----
    void value_row(const std::string& tag, GuestAddr v) {
        if (!v) {
            out.push_back(tag + " = null");
            return;
        }
        auto [ch, cn] = get_hs(v, 4);
        (void)ch;
        const GuestAddr pv = qi_ptr(v, pv_iid());
        if (!pv) {
            out.push_back(fmt("%s = <%s, not IPropertyValue>", tag.c_str(), cn.c_str()));
            return;
        }
        const u32 t = get_u32(pv, 6).second;
        std::string l = fmt("%s = class %s type %d ", tag.c_str(), cn.c_str(), static_cast<int>(t));
        switch (t) {
            case kUInt8: l += fmt("u8 %u", get_u8(pv, 8, 0).second); break;
            case kInt32: l += fmt("i32 %d", static_cast<i32>(get_u32(pv, 11).second)); break;
            case kUInt32: l += fmt("u32 %u", get_u32(pv, 12).second); break;
            case kInt64: l += fmt("i64 %lld", static_cast<long long>(get_u64(pv, 13).second)); break;
            case kUInt64: {
                const u64 x = get_u64(pv, 14).second;
                l += fmt("u64 %llu (0x%llx)", static_cast<unsigned long long>(x), static_cast<unsigned long long>(x));
                break;
            }
            case kDouble: {
                const u64 x = get_u64(pv, 16).second;
                double d;
                std::memcpy(&d, &x, 8);
                l += fmt("f64 %.17g", d);
                break;
            }
            case kBoolean: l += fmt("bool %d", get_u8(pv, 18, 0).second); break;
            case kGuid: {
                const GuestAddr o = alloc(16);
                (void)vcall(pv, 20, {o});
                MfGuid g{};
                (void)MfAttributeStore::read_guid(marshaler, o, g);
                l += "guid " + gs(g);
                break;
            }
            case kString: l += "str \"" + get_hs(pv, 19).second + "\""; break;
            case kUInt8Array: {
                const GuestAddr n = alloc(8), d = alloc(8);
                (void)vcall(pv, 26, {n, d});
                const u32 len = rd32(n);
                l += fmt("u8[%u]", len);
                const GuestAddr data = static_cast<GuestAddr>(rd_ptr(d));
                for (u32 i = 0; i < len && i < 64; ++i) l += fmt(" %02x", memory.read_u8(data + i).value());
                break;
            }
            case kInspectable: l += "inspectable"; break;
            default: l += "(other)"; break;
        }
        auto [h32, v32] = get_u32(pv, 12);
        auto [h64, v64] = get_u64(pv, 14);
        l += fmt(" | GetUInt32 %08x %u GetUInt64 %08x %llu", h32, v32, h64, static_cast<unsigned long long>(v64));
        out.push_back(l);
        (void)rel(pv);
    }
    void dump_props(const std::string& tag, GuestAddr ins) {
        u32 hr = 0;
        const GuestAddr mep = qi_ptr(ins, iid("IMediaEncodingProperties"), &hr);
        if (!mep) {
            out.push_back(fmt("%s IMediaEncodingProperties %08x", tag.c_str(), hr));
            return;
        }
        auto ty = get_hs(mep, 7);
        out.push_back(fmt("%s Type %08x \"%s\"", tag.c_str(), ty.first, ty.second.c_str()));
        auto st = get_hs(mep, 9);
        out.push_back(fmt("%s Subtype %08x \"%s\"", tag.c_str(), st.first, st.second.c_str()));
        auto [ph, map] = get_ptr(mep, 6);
        out.push_back(fmt("%s Properties %08x %s", tag.c_str(), ph, map ? "set" : "null"));
        if (map) {
            out.push_back(fmt("%s Properties class %s", tag.c_str(), get_hs(map, 4).second.c_str()));
            out.push_back(fmt("%s Properties size %u", tag.c_str(), get_u32(map, 7).second));
            const GuestAddr it = qi_ptr(map, MfObjectTable::iid(MfIface::WinrtIterable));
            auto [fh, cur] = get_ptr(it, 6);
            (void)fh;
            int idx = 0;
            while (get_u8(cur, 7, 0).second) {
                auto [c, kv] = get_ptr(cur, 6);
                (void)c;
                const GuestAddr ko = alloc(16);
                (void)vcall(kv, 6, {ko});
                MfGuid k{};
                (void)MfAttributeStore::read_guid(marshaler, ko, k);
                auto [vh, v] = get_ptr(kv, 7);
                (void)vh;
                value_row(fmt("%s  [%d] %s", tag.c_str(), idx++, gs(k).c_str()), v);
                (void)rel(v);
                (void)rel(kv);
                (void)get_u8(cur, 8, 0);
            }
            (void)rel(cur);
            (void)rel(it);
            (void)rel(map);
        }
        (void)rel(mep);
        if (const GuestAddr vp = qi_ptr(ins, iid("IVideoEncodingProperties"))) {
            auto b = get_u32(vp, 7), w = get_u32(vp, 9), h = get_u32(vp, 11);
            out.push_back(fmt("%s video Bitrate %08x %u Width %08x %u Height %08x %u", tag.c_str(), b.first, b.second,
                              w.first, w.second, h.first, h.second));
            for (int which = 0; which < 2; ++which) {
                auto [rh, r] = get_ptr(vp, which == 0 ? 12 : 13);
                u32 nu = 0, de = 0;
                if (r) {
                    nu = get_u32(r, 7).second;
                    de = get_u32(r, 9).second;
                    (void)rel(r);
                }
                out.push_back(fmt("%s video %s %08x %u/%u", tag.c_str(), which == 0 ? "FrameRate" : "PixelAspectRatio",
                                  rh, nu, de));
            }
            if (const GuestAddr v2 = qi_ptr(ins, iid("IVideoEncodingProperties2"))) {
                auto pid = get_u32(v2, 9, 7);
                out.push_back(fmt("%s video ProfileId %08x %d", tag.c_str(), pid.first, static_cast<i32>(pid.second)));
                const GuestAddr n = alloc(8), d = alloc(8);
                (void)memory.write_u32(n, 9);
                (void)marshaler.write_ptr(d, 0);
                const u32 uh = vcall(v2, 7, {n, d});
                out.push_back(fmt("%s video GetFormatUserData %08x %u %s", tag.c_str(), uh, rd32(n), rd_ptr(d) ? "set" : "null"));
                (void)rel(v2);
            }
            if (const GuestAddr v3 = qi_ptr(ins, iid("IVideoEncodingProperties3"))) {
                auto s3 = get_u32(v3, 6, 9);
                out.push_back(fmt("%s video StereoscopicVideoPackingMode %08x %d", tag.c_str(), s3.first, static_cast<int>(s3.second)));
                (void)rel(v3);
            }
            if (const GuestAddr v4 = qi_ptr(ins, iid("IVideoEncodingProperties4"))) {
                auto s4 = get_u32(v4, 6, 9);
                out.push_back(fmt("%s video SphericalVideoFrameFormat %08x %d", tag.c_str(), s4.first, static_cast<int>(s4.second)));
                (void)rel(v4);
            }
            (void)rel(vp);
        }
        if (const GuestAddr ap = qi_ptr(ins, iid("IAudioEncodingProperties"))) {
            auto b = get_u32(ap, 7), c = get_u32(ap, 9), s = get_u32(ap, 11), bp = get_u32(ap, 13);
            out.push_back(fmt("%s audio Bitrate %08x %u ChannelCount %08x %u SampleRate %08x %u BitsPerSample %08x %u",
                              tag.c_str(), b.first, b.second, c.first, c.second, s.first, s.second, bp.first, bp.second));
            if (const GuestAddr a2 = qi_ptr(ins, iid("IAudioEncodingProperties2"))) {
                auto sp = get_u8(a2, 6, 9);
                out.push_back(fmt("%s audio IsSpatial %08x %d", tag.c_str(), sp.first, sp.second));
                (void)rel(a2);
            }
            if (const GuestAddr au = qi_ptr(ins, iid("IAudioEncodingPropertiesWithFormatUserData"))) {
                const GuestAddr n = alloc(8), d = alloc(8);
                (void)memory.write_u32(n, 9);
                (void)marshaler.write_ptr(d, 0);
                const u32 uh = vcall(au, 7, {n, d});
                out.push_back(fmt("%s audio GetFormatUserData %08x %u %s", tag.c_str(), uh, rd32(n), rd_ptr(d) ? "set" : "null"));
                (void)rel(au);
            }
            (void)rel(ap);
        }
    }
    void object_rows(const std::string& tag, GuestAddr u) {
        u32 hr = 0;
        const GuestAddr ins = qi_ptr(u, iid("IInspectable"), &hr);
        if (!ins) {
            out.push_back(fmt("%s IInspectable %08x", tag.c_str(), hr));
            return;
        }
        auto cn = get_hs(ins, 4);
        out.push_back(fmt("%s class %08x %s", tag.c_str(), cn.first, cn.second.c_str()));
        auto tl = get_u32(ins, 5, 9);
        out.push_back(fmt("%s trust %08x %d", tag.c_str(), tl.first, static_cast<int>(tl.second)));
        const GuestAddr n = alloc(8), arr = alloc(8);
        const u32 ih = vcall(ins, 3, {n, arr});
        std::string l = fmt("%s iids %08x %u", tag.c_str(), ih, rd32(n));
        for (u32 i = 0; i < rd32(n); ++i) {
            MfGuid g{};
            (void)MfAttributeStore::read_guid(marshaler, static_cast<GuestAddr>(rd_ptr(arr)) + 16 * i, g);
            l += " " + gs(g);
        }
        out.push_back(l);
        for (const auto& [name, g] : iids) {
            u32 qh = 0;
            const GuestAddr p = qi_ptr(u, g, &qh);
            out.push_back(fmt("%s QI %s -> %08x", tag.c_str(), name.c_str(), qh));
            (void)rel(p);
        }
        dump_props(tag, ins);
        auto [th, back] = t2p(u);
        out.push_back(fmt("%s MFCreateMediaTypeFromProperties -> %08x %s", tag.c_str(), th, back ? "set" : "null"));
        if (back) {
            dump_attrs(tag + " back", back);
            (void)rel(back);
        }
        (void)rel(ins);
    }
    /// Compares the rows printed with the recorded ones, skipping recorded
    /// lines @p skip accepts.
    template <class Skip>
    void expect_rows(const std::string& probe, const std::string& section, Skip skip) {
        std::vector<std::string> want;
        for (auto l : Recording::load(probe, is64 ? 64 : 32).section(section)) {
            if (skip(l)) continue;
            // Documentation-gap deviation: Windows' video GetIids ends with the
            // undocumented {d3fe4147-...}; Vitreo does not list it (its QI is refused).
            static const std::string kD3fe = " {d3fe4147-978a-4943-a6c0-80021842eacd}";
            static const std::string kEight = " iids 00000000 8 ";
            const usize at = l.find(kEight);
            if (at != std::string::npos && l.size() >= kD3fe.size() &&
                l.compare(l.size() - kD3fe.size(), kD3fe.size(), kD3fe) == 0) {
                l.erase(l.size() - kD3fe.size());
                l.replace(at, kEight.size(), " iids 00000000 7 ");
            }
            want.push_back(l);
        }
        if (const char* dump = std::getenv("VITREO_MF_ROWS_DUMP")) {  // a diff aid: the rows printed
            if (FILE* f = std::fopen((std::string(dump) + "." + section + (is64 ? ".64" : ".32")).c_str(), "w")) {
                for (const auto& l : out) std::fprintf(f, "%s\n", l.c_str());
                std::fclose(f);
            }
        }
        usize bad = 0;
        for (usize i = 0; i < std::max(want.size(), out.size()) && bad < 12; ++i) {
            const std::string w = i < want.size() ? want[i] : "<none>";
            const std::string g = i < out.size() ? out[i] : "<none>";
            if (w != g) {
                ++bad;
                ADD_FAILURE() << "row " << i << "\n  recorded: " << w << "\n  vitreo:   " << g;
            }
        }
        EXPECT_EQ(out.size(), want.size());
        EXPECT_GT(want.size(), 10u) << section;
        std::printf("[ rows ] %s: %zu recorded rows compared\n", section.c_str(), want.size());
    }

    std::vector<std::pair<std::string, MfGuid>> iids;
    std::set<GuestAddr> hstrings;
    std::vector<std::string> out;
};

TEST_P(MfM7MediaProperties, PropertiesFromMediaTypeRowsReplay) {
    struct Case {
        std::string n;
        GuestAddr t;
    };
    std::vector<Case> cases;
    {
        const GuestAddr t = make_type(kVideo, fourcc(0x3231564e));
        attrs(t)->set_u64(marshaler, kFrameSize, (u64{176} << 32) | 144);
        attrs(t)->set_u64(marshaler, kFrameRate, (u64{30000} << 32) | 1001);
        attrs(t)->set_u64(marshaler, kPar, (u64{1} << 32) | 1);
        attrs(t)->set_u32(marshaler, kInterlace, 2);
        attrs(t)->set_u32(marshaler, kAvgBitrate, 1234567);
        attrs(t)->set_u32(marshaler, kStride, 176);
        cases.push_back({"NV12", t});
    }
    {
        const GuestAddr t = make_type(kVideo, fourcc(0x34363248));
        attrs(t)->set_u64(marshaler, kFrameSize, (u64{1280} << 32) | 720);
        attrs(t)->set_u64(marshaler, kFrameRate, (u64{30} << 32) | 1);
        attrs(t)->set_u32(marshaler, kProfile, 100);
        attrs(t)->set_u32(marshaler, kLevel, 31);
        attrs(t)->set_blob(marshaler, kSeqHeader, {0, 0, 0, 1, 0x67, 0x64, 0, 0x1f, 0, 0, 0, 1, 0x68, 0xee, 0x3c, 0x80});
        attrs(t)->set_u32(marshaler, kRotation, 90);
        cases.push_back({"H264", t});
    }
    cases.push_back({"Video no subtype", make_type(kVideo, {})});
    {
        const GuestAddr t = make_type(kAudio, fourcc(1));
        attrs(t)->set_u32(marshaler, kChannels, 2);
        attrs(t)->set_u32(marshaler, kRate, 48000);
        attrs(t)->set_u32(marshaler, kBits, 16);
        attrs(t)->set_u32(marshaler, kBlockAlign, 4);
        attrs(t)->set_u32(marshaler, kAvgBytes, 192000);
        attrs(t)->set_u32(marshaler, kIndependent, 1);
        cases.push_back({"PCM", t});
    }
    {
        const GuestAddr t = make_type(kAudio, fourcc(0x1610));
        attrs(t)->set_u32(marshaler, kChannels, 2);
        attrs(t)->set_u32(marshaler, kRate, 44100);
        attrs(t)->set_u32(marshaler, kAvgBytes, 16000);
        attrs(t)->set_u32(marshaler, kAacPayload, 0);
        attrs(t)->set_blob(marshaler, kUserData, {0, 0, 0xfe, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x12, 0x10});
        cases.push_back({"AAC", t});
    }
    cases.push_back({"Float no fields", make_type(kAudio, fourcc(3))});
    {
        const GuestAddr t = make_type(kImage, kJpeg);
        attrs(t)->set_u64(marshaler, kFrameSize, (u64{640} << 32) | 480);
        cases.push_back({"Image JPEG", t});
    }
    cases.push_back({"Stream", make_type(kStream, {})});
    cases.push_back({"Stream MPEG4 container", make_type(kStream, kMpeg4Container)});
    cases.push_back({"Metadata", make_type(kMetadata, {})});
    cases.push_back({"Binary", make_type(kBinary, {})});
    cases.push_back({"SAMI", make_type(kSami, {})});
    cases.push_back({"Empty", make_type({}, {})});
    {
        const GuestAddr t = make_type(kVideo, fourcc(0x16));
        set_double(t, kFrameSize, 1.5);
        attrs(t)->set_u64(marshaler, cg(7), 0x1122334455667788ull);
        set_string(t, cg(8), u"hello");
        MfAttributeStore::Item unk;
        unk.key = cg(9);
        unk.vt = kVtUnknown;
        unk.punk = make_type({}, {});
        set_item(t, unk);
        (void)rel(unk.punk);
        cases.push_back({"RGB32 odd items", t});
    }
    for (auto& c : cases) {
        const std::string tag = "[" + c.n + "]";
        dump_attrs(tag, c.t);
        u32 hr = 0;
        const GuestAddr u = p2t(c.t, iid("IUnknown"), &hr);
        out.push_back(fmt("%s MFCreatePropertiesFromMediaType(IUnknown) -> %08x %s", tag.c_str(), hr, u ? "set" : "null"));
        for (const auto& [name, g] : iids) {
            u32 h = 0;
            const GuestAddr p = p2t(c.t, g, &h);
            out.push_back(fmt("%s MFCreatePropertiesFromMediaType(%s) -> %08x %s", tag.c_str(), name.c_str(), h,
                              p == 1 ? "untouched" : p ? "set" : "null"));
            if (p && p != 1) (void)rel(p);
        }
        if (u) {
            object_rows(tag, u);
            const GuestAddr u2 = p2t(c.t, iid("IUnknown"));
            out.push_back(fmt("%s second object %s", tag.c_str(), u2 == u ? "same" : "different"));
            (void)rel(u2);
            out.push_back(fmt("%s release -> %u", tag.c_str(), rel(u)));
        }
    }
    // [mut]: facets and the map agree; inserts and removals through the map.
    {
        const GuestAddr t = cases[0].t;
        const GuestAddr u = p2t(t, iid("IUnknown"));
        const GuestAddr vp = qi_ptr(u, iid("IVideoEncodingProperties"));
        out.push_back(fmt("[mut] put_Width 320 -> %08x", vcall(vp, 8, {320})));
        out.push_back(fmt("[mut] put_Height 240 -> %08x", vcall(vp, 10, {240})));
        out.push_back(fmt("[mut] put_Bitrate 5 -> %08x", vcall(vp, 6, {5})));
        GuestAddr r = get_ptr(vp, 12).second;
        out.push_back(fmt("[mut] FrameRate put_Numerator 25 -> %08x", vcall(r, 6, {25})));
        out.push_back(fmt("[mut] FrameRate put_Denominator 0 -> %08x", vcall(r, 8, {0})));
        (void)rel(r);
        r = get_ptr(vp, 12).second;
        out.push_back(fmt("[mut] FrameRate again %u/%u", get_u32(r, 7).second, get_u32(r, 9).second));
        (void)rel(r);
        const GuestAddr mep = qi_ptr(u, iid("IMediaEncodingProperties"));
        out.push_back(fmt("[mut] put_Subtype \"H264\" -> %08x", vcall(mep, 8, {mk(u"H264")})));
        out.push_back(fmt("[mut] put_Subtype \"NotAFormat\" -> %08x", vcall(mep, 8, {mk(u"NotAFormat")})));
        out.push_back(fmt("[mut] put_Subtype guid string -> %08x", vcall(mep, 8, {mk(u"{3231564E-0000-0010-8000-00AA00389B71}")})));
        const GuestAddr map = get_ptr(mep, 6).second;
        u32 h = 0;
        u8 rep = 0;
        GuestAddr v = fake_value(fv(kUInt32, 77, "Windows.Foundation.IReference`1<UInt32>"));
        map_insert(map, cg(7), v, &h, &rep);
        (void)rel(v);
        out.push_back(fmt("[mut] Insert custom u32 -> %08x replaced %d", h, rep));
        v = fake_value(fv(kInt32, -3, "Windows.Foundation.IReference`1<Int32>"));
        map_insert(map, cg(8), v, &h, &rep);
        (void)rel(v);
        out.push_back(fmt("[mut] Insert custom i32 -> %08x replaced %d", h, rep));
        v = fake_value(fv(kBoolean, 1, "Windows.Foundation.IReference`1<Boolean>"));
        map_insert(map, cg(9), v, &h, &rep);
        (void)rel(v);
        out.push_back(fmt("[mut] Insert custom bool -> %08x replaced %d", h, rep));
        map_insert(map, cg(10), 0, &h, &rep);
        out.push_back(fmt("[mut] Insert custom null -> %08x", h));
        out.push_back(fmt("[mut] Remove MF_MT_INTERLACE_MODE -> %08x", map_remove(map, kInterlace)));
        out.push_back(fmt("[mut] Remove absent -> %08x", map_remove(map, cg(0xff))));
        auto [lh, lv] = map_lookup(map, cg(0xff));
        out.push_back(fmt("[mut] Lookup absent -> %08x %s", lh, lv ? "set" : "null"));
        std::vector<u64> a;
        push_guid(a, kSub);
        const GuestAddr hk = alloc(8);
        (void)memory.write_u8(hk, 9);
        a.push_back(hk);
        const u32 hkh = vcall(map, 8, a);
        out.push_back(fmt("[mut] HasKey MF_MT_SUBTYPE -> %08x %d", hkh, memory.read_u8(hk).value()));
        auto [vh, view] = get_ptr(map, 9);
        out.push_back(fmt("[mut] GetView -> %08x %s", vh, view ? "set" : "null"));
        (void)rel(view);
        out.push_back("[mut] source type untouched:");
        dump_attrs("[mut] source", t);
        object_rows("[mut]", u);
        out.push_back(fmt("[mut] Clear -> %08x", vcall(map, 12)));
        object_rows("[mut cleared]", u);
        (void)rel(map);
        (void)rel(mep);
        (void)rel(vp);
        (void)rel(u);
    }
    {
        u32 h = 0;
        const GuestAddr o = out_ptr();
        h = call32("mfplat.dll", "MFCreatePropertiesFromMediaType", {0, put_guid(iid("IUnknown")), o});
        out.push_back(fmt("MFCreatePropertiesFromMediaType(NULL type, IUnknown) -> %08x", h));
        h = call32("mfplat.dll", "MFCreatePropertiesFromMediaType", {cases[0].t, put_guid(iid("IUnknown")), 0});
        out.push_back(fmt("MFCreatePropertiesFromMediaType(type, IUnknown, NULL out) -> %08x", h));
    }
    for (auto& c : cases) (void)rel(c.t);
    expect_rows("mf_m7_winrt_probe", "M7 winrt properties", [](const std::string& l) {
        return l.rfind("iid ", 0) == 0 || l.rfind("[activated", 0) == 0 || l == "32" || l == "64";
    });
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}


/// The more section's facet, collection, order and weak-reference rows
/// (MoreFacetsAndCollectionsRowsReplay), and the bitness / iid lines.
bool more_facet_or_collection_row(const std::string& l) {
    return l == "32" || l == "64" || l.rfind("iid ", 0) == 0 || l.rfind("audio ", 0) == 0 || l.rfind("video ", 0) == 0 ||
               l.rfind("[", 0) == 0 || l.rfind("image ", 0) == 0 || l.rfind("container ", 0) == 0 ||
               l.rfind("ratio ", 0) == 0 || l.rfind("other ratio", 0) == 0 || l.rfind("par ", 0) == 0 ||
               l.rfind("copy ", 0) == 0 || l.rfind("3D_FORMAT", 0) == 0 || l.rfind("VIDEO_3D", 0) == 0 ||
               l.rfind("SPHERICAL", 0) == 0 || l.rfind("Properties twice", 0) == 0 || l.rfind("Lookup", 0) == 0 ||
               l.rfind("u64 ", 0) == 0 || l.rfind("u32 ", 0) == 0 || l.rfind("guid ", 0) == 0 || l.rfind("IReference", 0) == 0 ||
               l.rfind("Insert", 0) == 0 || l.rfind("HasKey", 0) == 0 || l.rfind("view", 0) == 0 || l.rfind("Current", 0) == 0 ||
               l.rfind("pair", 0) == 0 || l.rfind("GetMany", 0) == 0 || l.rfind("after", 0) == 0 || l.rfind("steps", 0) == 0 ||
               l.rfind("MoveNext", 0) == 0 || l.rfind("empty", 0) == 0 || l.rfind("order", 0) == 0 || l.rfind("same bin", 0) == 0 ||
               l.rfind("GetWeakReference", 0) == 0 || l.rfind("Resolve", 0) == 0;
}

TEST_P(MfM7MediaProperties, MoreSectionRowsReplay) {
    // A. Subtype names on a video, audio, image and container object, in the
    // statics' order (names as the recording prints them).
    {
        const char* kinds[] = {"video", "audio", "image", "container"};
        for (const auto& l : Recording::load("mf_m7_winrt_more_probe", is64 ? 64 : 32).section("M7 winrt more")) {
            if (l.rfind("subtype ", 0) != 0) continue;
            const usize q1 = l.find('"'), q2 = l.find('"', q1 + 1);
            const std::string head = l.substr(0, q1 - 1);
            const std::string name = l.substr(q1 + 1, q2 - q1 - 1);
            std::string row = head + " \"" + name + "\":";
            for (int k = 0; k < 4; ++k) {
                const GuestAddr o = activate(kinds[k]);
                GuestAddr mep = 0;
                const GuestAddr map = props_map(o, &mep);
                if (k == 2) (void)map_remove(map, kFrameSize);
                const u32 h = vcall(mep, 8, {mk(std::u16string(name.begin(), name.end()))});
                row += fmt(" %s %08x %s \"%s\"", kinds[k], h, guid_at(map, kSub).c_str(), get_hs(mep, 9).second.c_str());
                for (GuestAddr q : {map, mep, o}) (void)rel(q);
            }
            out.push_back(row);
        }
    }
    // B. Spellings on a video object.
    for (const char16_t* w : {u"nv12", u"NV12", u"Nv12", u"h264", u"", u"{3231564e-0000-0010-8000-00aa00389b71}",
                              u"3231564E-0000-0010-8000-00AA00389B71", u"{3231564E-0000-0010-8000-00AA00389B71}",
                              u"{12345678-1234-1234-1234-123456789abc}", u" NV12", u"NV12 ", u"AAC", u"MPEG4", u"PCM", u"JPEG"}) {
        const GuestAddr o = activate("video");
        GuestAddr mep = 0;
        const GuestAddr map = props_map(o, &mep);
        const u32 h = vcall(mep, 8, {mk(w)});
        const std::string back = get_hs(mep, 9).second;
        const u32 n = get_u32(map, 7).second;
        out.push_back(fmt("spelling \"%s\" -> %08x get \"%s\" map %s size %u", narrow(w).c_str(), h, back.c_str(),
                          guid_at(map, kSub).c_str(), n));
        FakeValue gv = fv(kGuid, 0, "Windows.Foundation.IReference`1<Guid>");
        gv.g = fourcc(0x32595559);
        const GuestAddr v = fake_value(gv);
        map_insert(map, kSub, v);
        (void)rel(v);
        out.push_back(fmt("spelling \"%s\" then map YUY2 -> get \"%s\"", narrow(w).c_str(), get_hs(mep, 9).second.c_str()));
        for (GuestAddr q : {map, mep, o}) (void)rel(q);
    }
    // C. Majors and subtypes.
    {
        const MfGuid abcd = fourcc(0x44434241);
        const MfGuid kRgb32Image = mf_guid(0x00000016, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
        const MfGuid kAsf = mf_guid(0x430f6f6e, 0xb6bf, 0x4fc1, 0xa0, 0xbd, 0x9e, 0xe4, 0x6e, 0xee, 0x2a, 0xfb);
        const MfGuid kScript = mf_guid(0x72178c22, 0xe45b, 0x11d5, 0xbc, 0x2a, 0x00, 0xb0, 0xd0, 0xf3, 0xf4, 0xab);
        const MfGuid kHtml = mf_guid(0x72178c24, 0xe45b, 0x11d5, 0xbc, 0x2a, 0x00, 0xb0, 0xd0, 0xf3, 0xf4, 0xab);
        const MfGuid kProtected = mf_guid(0x7b4b6fe6, 0x9d04, 0x4494, 0xbe, 0x14, 0x7e, 0x0b, 0xd0, 0x76, 0xc8, 0xe4);
        const MfGuid kSubtitle = mf_guid(0xa6d13581, 0xed50, 0x4e65, 0xae, 0x08, 0x26, 0x06, 0x55, 0x76, 0xaa, 0xcc);
        const MfGuid kFileTransfer = mf_guid(0x72178c26, 0xe45b, 0x11d5, 0xbc, 0x2a, 0x00, 0xb0, 0xd0, 0xf3, 0xf4, 0xab);
        const MfGuid kDefault = mf_guid(0x81a412e6, 0x8103, 0x4b06, 0x85, 0x7f, 0x18, 0x62, 0x78, 0x10, 0x24, 0xac);
        const MfGuid kTopo = mf_guid(0x3e3df610, 0x394a, 0x40b2, 0x9d, 0xea, 0x3b, 0xab, 0x65, 0x0b, 0xeb, 0xf2);
        const std::pair<const char*, std::pair<MfGuid, MfGuid>> mt[] = {
            {"video ABCD", {kVideo, abcd}}, {"video custom", {kVideo, cg(1)}}, {"audio ABCD", {kAudio, abcd}},
            {"audio custom", {kAudio, cg(1)}}, {"image PNG", {kImage, kRgb32Image}}, {"image custom", {kImage, cg(1)}},
            {"stream ASF", {kStream, kAsf}}, {"stream custom", {kStream, cg(1)}}, {"metadata custom", {kMetadata, cg(1)}},
            {"binary custom", {kBinary, cg(1)}}, {"sami custom", {kSami, cg(1)}}, {"script custom", {kScript, cg(1)}},
            {"html custom", {kHtml, cg(1)}}, {"protected custom", {kProtected, cg(1)}},
            {"subtitle custom", {kSubtitle, cg(1)}}, {"filetransfer custom", {kFileTransfer, cg(1)}},
            {"default custom", {kDefault, cg(1)}}, {"custom major", {cg(2), fourcc(0x3231564e)}},
            {"no major NV12", {MfGuid{}, fourcc(0x3231564e)}}, {"container key major", {kTopo, cg(1)}}};
        for (const auto& [n, ms] : mt) {
            const GuestAddr t = make_type(ms.first, ms.second);
            u32 h = 0;
            const GuestAddr u = p2t(t, iid("IUnknown"), &h);
            std::string l = fmt("major %s -> %08x %s", n, h, u ? "set" : "null");
            if (u) {
                const std::string cn = get_hs(u, 4).second;
                GuestAddr mep = 0;
                const GuestAddr map = props_map(u, &mep);
                l += fmt(" class %s type \"%s\" subtype \"%s\" size %u", cn.c_str(), get_hs(mep, 7).second.c_str(),
                         get_hs(mep, 9).second.c_str(), get_u32(map, 7).second);
                for (GuestAddr q : {map, mep, u}) (void)rel(q);
            }
            out.push_back(l);
            (void)rel(t);
        }
    }
    // D. Reverse conversion of every value type under typed keys.
    {
        FakeValue str = fv(kString, 0, "Windows.Foundation.IReference`1<String>");
        str.s = u"bc";
        FakeValue one = str, empty = str;
        one.s = u"a";
        empty.s = u"";
        FakeValue g = fv(kGuid, 0, "Windows.Foundation.IReference`1<Guid>");
        g.g = fourcc(0x32595559);
        FakeValue ts = fv(kTimeSpan, 987654321, "Windows.Foundation.IReference`1<TimeSpan>");
        FakeValue arr = fv(kUInt8Array, 0, "Windows.Foundation.IReferenceArray`1<UInt8>");
        arr.bytes = {1, 2, 3};
        FakeValue arr0 = fv(kUInt8Array, 0, "Windows.Foundation.IReferenceArray`1<UInt8>");
        const GuestAddr audio = activate("audio");
        std::vector<std::pair<const char*, GuestAddr>> vals = {
            {"Empty", fake_value(fv(kEmpty, 0, "Windows.Foundation.PropertyValue"))},
            {"UInt8", fake_value(fv(kUInt8, 200, "Windows.Foundation.IReference`1<UInt8>"))},
            {"Int16", fake_value(fv(kInt16, -2, "Windows.Foundation.IReference`1<Int16>"))},
            {"UInt16", fake_value(fv(kUInt16, 65000, "Windows.Foundation.IReference`1<UInt16>"))},
            {"Int32", fake_value(fv(kInt32, -3, "Windows.Foundation.IReference`1<Int32>"))},
            {"UInt32", fake_value(fv(kUInt32, 4000000000.0L, "Windows.Foundation.IReference`1<UInt32>"))},
            {"Int64", fake_value(fv64(kInt64, static_cast<u64>(i64{-5}), "Windows.Foundation.IReference`1<Int64>"))},
            {"UInt64", fake_value(fv64(kUInt64, 0x1122334455667788ull, "Windows.Foundation.IReference`1<UInt64>"))},
            {"Single", fake_value(fv(kSingle, 2.75L, "Windows.Foundation.IReference`1<Single>"))},
            {"Double", fake_value(fv(kDouble, -1.5L, "Windows.Foundation.IReference`1<Double>"))},
            {"Double big", fake_value(fv(kDouble, 1e30L, "Windows.Foundation.IReference`1<Double>"))},
            {"Char16", fake_value(fv(kChar16, 'Z', "Windows.Foundation.IReference`1<Char16>"))},
            {"Boolean", fake_value(fv(kBoolean, 1, "Windows.Foundation.IReference`1<Boolean>"))},
            {"String", fake_value(str)},
            {"Guid", fake_value(g)},
            {"DateTime", fake_value(fv(kDateTime, 123456789, "Windows.Foundation.IReference`1<DateTime>"))},
            {"TimeSpan", fake_value(ts)},
            {"Point", fake_value(fv(kPoint, 0, "Windows.Foundation.IReference`1<Point>"))},
            {"Size", fake_value(fv(kSize, 0, "Windows.Foundation.IReference`1<Size>"))},
            {"Rect", fake_value(fv(kRect, 0, "Windows.Foundation.IReference`1<Rect>"))},
            {"UInt8Array", fake_value(arr)},
            {"UInt8Array empty", fake_value(arr0)},
            {"Int32Array", fake_value(fv(kInt32Array, 0, "Windows.Foundation.IReferenceArray`1<Int32>"))},
            {"StringArray", fake_value(fv(kStringArray, 0, "Windows.Foundation.IReferenceArray`1<String>"))},
            {"Inspectable (audio properties)", audio},
            {"String one char", fake_value(one)},
            {"String empty", fake_value(empty)}};
        const std::pair<const char*, MfGuid> keys[] = {{"custom", cg(0x40)}, {"FRAME_SIZE(u64)", kFrameSize},
                                                       {"INTERLACE(u32)", kInterlace}, {"SUBTYPE(guid)", kSub},
                                                       {"USER_DATA(blob)", kUserData}, {"MAJOR(guid)", kMajor}};
        for (const auto& [kn, k] : keys) {
            for (const auto& [vn, v] : vals) {
                const GuestAddr o = activate("video");
                GuestAddr mep = 0;
                const GuestAddr map = props_map(o, &mep);
                (void)vcall(mep, 8, {mk(u"NV12")});
                u32 ih = 0;
                u8 rep = 9;
                map_insert(map, k, v, &ih, &rep);
                std::string l = fmt("rev %s %s: insert %08x rep %d", kn, vn, ih, rep);
                auto [h, t] = t2p(o);
                l += fmt(" -> %08x", h);
                if (t) {
                    auto it = attrs(t)->get(k);
                    if (!it) {
                        l += " item c00d36e6 vt 0";
                    } else {
                        l += fmt(" item 00000000 vt %u", it->vt);
                        if (it->vt == kVtUi4) l += fmt(" %u", it->u32v);
                        else if (it->vt == kVtUi8) l += fmt(" 0x%llx", static_cast<unsigned long long>(it->u64v));
                        else if (it->vt == kVtR8) l += fmt(" %.17g", it->dbl);
                        else if (it->vt == kVtClsid) l += " " + gs(it->guid);
                        else if (it->vt == kVtLpwstr) l += " \"" + narrow(it->str) + "\"";
                        else if (it->vt == kVtBlob) {
                            l += fmt(" [%zu]", it->blob.size());
                            for (u8 b : it->blob) l += fmt(" %02x", b);
                        } else if (it->vt == kVtUnknown) l += std::string(" unk ") + (it->punk ? "set" : "null");
                    }
                    l += fmt(" count %zu", attrs(t)->items().size());
                    (void)rel(t);
                }
                out.push_back(l);
                for (GuestAddr q : {map, mep, o}) (void)rel(q);
            }
        }
        for (const auto& [vn, v] : vals) (void)rel(v);
    }
    // D2. Empty maps and the map itself.
    for (const char* k : {"video", "audio", "image", "container"}) {
        const char* cls = std::strcmp(k, "video") == 0 ? "Video" : std::strcmp(k, "audio") == 0 ? "Audio" : std::strcmp(k, "image") == 0 ? "Image" : "Container";
        const GuestAddr o = activate(k);
        const GuestAddr map = props_map(o);
        (void)vcall(map, 12);
        auto [h, t] = t2p(o);
        out.push_back(fmt("rev empty map Windows.Media.MediaProperties.%sEncodingProperties -> %08x count %zu", cls, h,
                          t ? attrs(t)->items().size() : 99));
        (void)rel(t);
        auto [h2, t2] = t2p(map);
        out.push_back(fmt("rev the map itself Windows.Media.MediaProperties.%sEncodingProperties -> %08x %s", cls, h2, t2 ? "set" : "null"));
        (void)rel(t2);
        (void)rel(map);
        (void)rel(o);
    }
    expect_rows("mf_m7_winrt_more_probe", "M7 winrt more", more_facet_or_collection_row);
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfM7MediaProperties, MoreFacetsAndCollectionsRowsReplay) {
    const MfGuid k3d = mf_guid(0x5315d8a0, 0x87c5, 0x4697, 0xb7, 0x93, 0x66, 0x06, 0xc6, 0x7c, 0x04, 0x9b);
    const MfGuid kVideo3D = mf_guid(0xcb5e88cf, 0x7b5b, 0x476b, 0x85, 0xaa, 0x1c, 0xa5, 0xae, 0x18, 0x75, 0x55);
    const MfGuid kSph = mf_guid(0x4a8fc407, 0x6ea1, 0x46c8, 0xb5, 0x67, 0x69, 0x71, 0xd4, 0xa1, 0x39, 0xc3);
    const MfGuid kSphOn = mf_guid(0xa51da449, 0x3fdc, 0x478c, 0xbc, 0xb5, 0x30, 0xbe, 0x76, 0x59, 0x5f, 0x55);
    auto u32v = [&](u32 k) { return fake_value(fv(kUInt32, k, "Windows.Foundation.IReference`1<UInt32>")); };
    // E. Audio facets.
    {
        const GuestAddr t = make_type(kAudio, fourcc(1));
        const GuestAddr u = p2t(t, iid("IUnknown"));
        const GuestAddr ap = qi_ptr(u, iid("IAudioEncodingProperties"));
        GuestAddr mep = 0;
        const GuestAddr map = props_map(u, &mep);
        out.push_back(fmt("audio put_Bitrate 128001 -> %08x", vcall(ap, 6, {128001})));
        out.push_back(fmt("audio put_ChannelCount 6 -> %08x", vcall(ap, 8, {6})));
        out.push_back(fmt("audio put_SampleRate 44100 -> %08x", vcall(ap, 10, {44100})));
        out.push_back(fmt("audio put_BitsPerSample 24 -> %08x", vcall(ap, 12, {24})));
        const GuestAddr au = qi_ptr(u, iid("IAudioEncodingPropertiesWithFormatUserData"));
        const GuestAddr ud = put_bytes({9, 8, 7});
        out.push_back(fmt("audio SetFormatUserData 3 -> %08x", vcall(au, 6, {3, ud})));
        out.push_back(fmt("audio SetFormatUserData NULL 0 -> %08x", vcall(au, 6, {0, 0})));
        out.push_back(fmt("audio SetFormatUserData 3 again -> %08x", vcall(au, 6, {3, ud})));
        {
            const GuestAddr n = alloc(8), d = alloc(8);
            const u32 h = vcall(au, 7, {n, d});
            out.push_back(fmt("audio GetFormatUserData -> %08x %u", h, rd32(n)));
        }
        out.push_back(fmt("audio GetFormatUserData(NULL, NULL) -> %08x", vcall(au, 7, {0, 0})));
        object_rows("[facets audio]", u);
        const GuestAddr a3 = qi_ptr(u, iid("IAudioEncodingProperties3"));
        auto [ch, cp] = get_ptr(a3, 6);
        out.push_back(fmt("audio Copy -> %08x %s", ch, cp == ap ? "same" : cp ? "new" : "null"));
        if (cp) {
            object_rows("[audio copy]", cp);
            (void)rel(cp);
        }
        out.push_back(fmt("audio Copy(NULL) -> %08x", vcall(a3, 6, {0})));
        out.push_back(fmt("audio put_Bitrate 7 -> %08x", vcall(ap, 6, {7})));
        out.push_back(fmt("audio get_Bitrate after 7 = %u", get_u32(ap, 7).second));
        (void)map_remove(map, kAvgBytes);
        auto b = get_u32(ap, 7, 9);
        out.push_back(fmt("audio get_Bitrate without avg bytes -> %08x %u", b.first, b.second));
        GuestAddr v = u32v(999);
        map_insert(map, kAvgBitrate, v);
        (void)rel(v);
        b = get_u32(ap, 7, 9);
        out.push_back(fmt("audio get_Bitrate with AVG_BITRATE only -> %08x %u", b.first, b.second));
        v = fake_value(fv64(kUInt64, 5, "Windows.Foundation.IReference`1<UInt64>"));
        map_insert(map, kChannels, v);
        (void)rel(v);
        b = get_u32(ap, 9, 9);
        out.push_back(fmt("audio get_ChannelCount as UInt64 -> %08x %u", b.first, b.second));
        v = fake_value(fv(kDouble, 5.5L, "Windows.Foundation.IReference`1<Double>"));
        map_insert(map, kChannels, v);
        (void)rel(v);
        b = get_u32(ap, 9, 9);
        out.push_back(fmt("audio get_ChannelCount as Double -> %08x %u", b.first, b.second));
        v = fake_value(fv(kString, 0, "Windows.Foundation.IReference`1<String>"));
        map_insert(map, kChannels, v);
        (void)rel(v);
        b = get_u32(ap, 9, 9);
        out.push_back(fmt("audio get_ChannelCount as String -> %08x %u", b.first, b.second));
        out.push_back(fmt("audio get_ChannelCount(NULL) -> %08x", vcall(ap, 9, {0})));
        const GuestAddr a2 = qi_ptr(u, iid("IAudioEncodingProperties2"));
        const std::pair<const char*, MfGuid> sk[] = {
            {"SPATIAL_AUDIO_MAX_DYNAMIC_OBJECTS", mf_guid(0xdcfba24a, 0x2609, 0x4240, 0xa7, 0x21, 0x3f, 0xae, 0xa7, 0x6a, 0x4d, 0xf9)},
            {"SPATIAL_AUDIO_DATA_PRESENT", mf_guid(0x6842f6e7, 0xd43e, 0x4ebb, 0x9c, 0x9c, 0xc9, 0x6f, 0x41, 0x78, 0x48, 0x63)},
            {"SPATIAL_AUDIO_IS_PREVIRTUALIZED", mf_guid(0x4eacab51, 0xffe5, 0x421a, 0xa2, 0xa7, 0x8b, 0x74, 0x09, 0xa1, 0xca, 0xc4)},
            {"SPATIAL_AUDIO_MAX_METADATA_ITEMS", mf_guid(0x11aa80b4, 0xe0da, 0x47c6, 0x80, 0x60, 0x96, 0xc1, 0x25, 0x9a, 0xe5, 0x0d)}};
        for (const auto& [n, k] : sk) {
            for (u32 val : {0u, 1u}) {
                v = u32v(val);
                map_insert(map, k, v);
                (void)rel(v);
                auto sp = get_u8(a2, 6, 9);
                out.push_back(fmt("audio IsSpatial with %s %u -> %08x %d", n, val, sp.first, sp.second));
            }
            (void)map_remove(map, k);
        }
        const std::pair<const char*, MfGuid> subs[] = {
            {"AC3", mf_guid(0xe06d802c, 0xdb46, 0x11cf, 0xb4, 0xd1, 0x00, 0x80, 0x5f, 0x6c, 0xbb, 0xea)},
            {"DDPlus", mf_guid(0xa7fb87af, 0x2d02, 0x42fb, 0xa4, 0xd4, 0x05, 0xcd, 0x93, 0x84, 0x3b, 0xdd)},
            {"AC4", fourcc(0xac40)},
            {"Float_SpatialObjects", mf_guid(0xfa39cd94, 0xbc64, 0x4ab1, 0x9b, 0x71, 0xdc, 0xd0, 0x9d, 0x5a, 0x7e, 0x7a)}};
        for (const auto& [n, g] : subs) {
            FakeValue gv = fv(kGuid, 0, "Windows.Foundation.IReference`1<Guid>");
            gv.g = g;
            v = fake_value(gv);
            map_insert(map, kSub, v);
            (void)rel(v);
            auto sp = get_u8(a2, 6, 9);
            out.push_back(fmt("audio IsSpatial subtype %s -> %08x %d name \"%s\"", n, sp.first, sp.second, get_hs(mep, 9).second.c_str()));
        }
        for (GuestAddr q : {a2, a3, au, map, mep, ap, u, t}) (void)rel(q);
    }
    // E. Video facets and ratios.
    {
        const GuestAddr t = make_type(kVideo, fourcc(0x34363248));
        const GuestAddr u = p2t(t, iid("IUnknown"));
        const GuestAddr v2 = qi_ptr(u, iid("IVideoEncodingProperties2"));
        GuestAddr mep = 0;
        const GuestAddr map = props_map(u, &mep);
        out.push_back(fmt("video put_ProfileId 77 -> %08x", vcall(v2, 8, {77})));
        out.push_back(fmt("video put_ProfileId -1 -> %08x", vcall(v2, 8, {0xffffffffu})));
        out.push_back(fmt("video SetFormatUserData 5 -> %08x", vcall(v2, 6, {5, put_bytes({0, 0, 0, 1, 0x67})})));
        {
            const GuestAddr n = alloc(8), d = alloc(8);
            const u32 h = vcall(v2, 7, {n, d});
            out.push_back(fmt("video GetFormatUserData -> %08x %u", h, rd32(n)));
        }
        const GuestAddr vp = qi_ptr(u, iid("IVideoEncodingProperties"));
        const GuestAddr fr = get_ptr(vp, 12).second, fr2 = get_ptr(vp, 12).second;
        out.push_back(fmt("video FrameRate twice %s", fr == fr2 ? "same" : "different"));
        ident("[ratio]", fr);
        out.push_back(fmt("ratio put_Numerator 24 (no key) -> %08x", vcall(fr, 6, {24})));
        out.push_back(fmt("other ratio reads %u/%u", get_u32(fr2, 7, 9).second, get_u32(fr2, 9, 9).second));
        const GuestAddr par = get_ptr(vp, 13).second;
        out.push_back(fmt("par put_Denominator 3 (no key) -> %08x", vcall(par, 8, {3})));
        out.push_back(fmt("ratio get_Numerator(NULL) -> %08x", vcall(par, 7, {0})));
        out.push_back(fmt("video get_FrameRate(NULL) -> %08x", vcall(vp, 12, {0})));
        out.push_back(fmt("video get_Width(NULL) -> %08x", vcall(vp, 9, {0})));
        out.push_back(fmt("video put_Width 7 (no height) -> %08x", vcall(vp, 8, {7})));
        object_rows("[facets video]", u);
        const GuestAddr v5 = qi_ptr(u, iid("IVideoEncodingProperties5"));
        auto [ch, cp] = get_ptr(v5, 6);
        out.push_back(fmt("video Copy -> %08x %s", ch, cp ? "new" : "null"));
        if (cp) {
            object_rows("[video copy]", cp);
            const GuestAddr m2 = qi_ptr(cp, iid("IMediaEncodingProperties"));
            const GuestAddr a = get_ptr(mep, 6).second, bm = get_ptr(m2, 6).second;
            const GuestAddr va = map_lookup(a, kSub).second, vb = map_lookup(bm, kSub).second;
            out.push_back(fmt("copy shares values %s, maps %s", va == vb ? "same" : "different", a == bm ? "same" : "different"));
            for (GuestAddr q : {va, vb, a, bm, m2, cp}) (void)rel(q);
        }
        const GuestAddr v3 = qi_ptr(u, iid("IVideoEncodingProperties3"));
        const GuestAddr v4 = qi_ptr(u, iid("IVideoEncodingProperties4"));
        for (u32 val : {1u, 2u, 3u, 7u}) {
            const GuestAddr x = u32v(val);
            map_insert(map, k3d, x);
            (void)rel(x);
            auto st = get_u32(v3, 6, 99);
            out.push_back(fmt("3D_FORMAT %u -> stereo %08x %d", val, st.first, static_cast<int>(st.second)));
        }
        for (u32 val : {1u, 2u}) {
            const GuestAddr x = u32v(val);
            map_insert(map, kVideo3D, x);
            (void)rel(x);
            auto st = get_u32(v3, 6, 99);
            out.push_back(fmt("VIDEO_3D %u -> stereo %08x %d", val, st.first, static_cast<int>(st.second)));
        }
        for (u32 val : {0u, 1u, 2u, 3u}) {
            GuestAddr x = u32v(val);
            map_insert(map, kSph, x);
            (void)rel(x);
            x = u32v(1);
            map_insert(map, kSphOn, x);
            (void)rel(x);
            auto sp = get_u32(v4, 6, 99);
            out.push_back(fmt("SPHERICAL_FORMAT %u (SPHERICAL 1) -> %08x %d", val, sp.first, static_cast<int>(sp.second)));
        }
        (void)map_remove(map, kSphOn);
        auto sp = get_u32(v4, 6, 99);
        out.push_back(fmt("SPHERICAL_FORMAT 3 without SPHERICAL -> %08x %d", sp.first, static_cast<int>(sp.second)));
        for (GuestAddr q : {map, v3, v4, fr, fr2, par, v5, vp, mep, v2, u, t}) (void)rel(q);
    }
    // E. Image facets; image and container copies.
    {
        const GuestAddr t = make_type(kImage, kJpeg);
        const GuestAddr u = p2t(t, iid("IUnknown"));
        const GuestAddr ip = qi_ptr(u, iid("IImageEncodingProperties"));
        out.push_back(fmt("image put_Width 640 -> %08x", vcall(ip, 6, {640})));
        out.push_back(fmt("image put_Height 480 -> %08x", vcall(ip, 8, {480})));
        object_rows("[facets image]", u);
        const GuestAddr i2 = qi_ptr(u, iid("IImageEncodingProperties2"));
        auto [ch, cp] = get_ptr(i2, 6);
        out.push_back(fmt("image Copy -> %08x", ch));
        if (cp) {
            object_rows("[image copy]", cp);
            (void)rel(cp);
        }
        for (GuestAddr q : {i2, ip, u, t}) (void)rel(q);
        const GuestAddr o = activate("container");
        const GuestAddr c2 = qi_ptr(o, iid("IContainerEncodingProperties2"));
        auto [cc, cco] = get_ptr(c2, 6);
        out.push_back(fmt("container Copy -> %08x", cc));
        if (cco) {
            object_rows("[container copy]", cco);
            (void)rel(cco);
        }
        (void)rel(c2);
        (void)rel(o);
    }
    // G. Map, view, iterator, pair and value contracts.
    {
        const GuestAddr t = make_type(kVideo, fourcc(0x3231564e));
        attrs(t)->set_u64(marshaler, kFrameSize, (u64{176} << 32) | 144);
        const GuestAddr u = p2t(t, iid("IUnknown"));
        GuestAddr mep = 0;
        const GuestAddr map = props_map(u, &mep);
        const GuestAddr map2 = get_ptr(mep, 6).second;
        out.push_back(fmt("Properties twice %s", map == map2 ? "same" : "different"));
        (void)rel(map2);
        ident("[map]", map);
        const GuestAddr a = map_lookup(map, kSub).second, b = map_lookup(map, kSub).second;
        out.push_back(fmt("Lookup twice %s", a == b ? "same" : "different"));
        ident("[value guid]", a);
        (void)rel(b);
        const GuestAddr fs = map_lookup(map, kFrameSize).second;
        ident("[value u64]", fs);
        {
            const GuestAddr pv = qi_ptr(fs, pv_iid());
            out.push_back(fmt("u64 IsNumericScalar %d", get_u8(pv, 7, 9).second));
            auto r8 = get_u8(pv, 8, 9);
            out.push_back(fmt("u64 GetUInt8 %08x %u", r8.first, 0u));
            out.push_back(fmt("u64 GetUInt8 value %u", r8.second));
            auto r = get_u32(pv, 9, 9);
            out.push_back(fmt("u64 GetInt16 %08x %d", r.first, static_cast<i16>(r.second)));
            r = get_u32(pv, 10, 9);
            out.push_back(fmt("u64 GetUInt16 %08x %u", r.first, static_cast<u16>(r.second)));
            r = get_u32(pv, 11, 9);
            out.push_back(fmt("u64 GetInt32 %08x %d", r.first, static_cast<i32>(r.second)));
            auto q = get_u64(pv, 13, 9);
            out.push_back(fmt("u64 GetInt64 %08x %lld", q.first, static_cast<long long>(q.second)));
            r = get_u32(pv, 15, 0);
            float f;
            std::memcpy(&f, &r.second, 4);
            out.push_back(fmt("u64 GetSingle %08x %g", r.first, f));
            q = get_u64(pv, 16, 0);
            double d;
            std::memcpy(&d, &q.second, 8);
            out.push_back(fmt("u64 GetDouble %08x %.17g", q.first, d));
            r = get_u32(pv, 17, 9);
            out.push_back(fmt("u64 GetChar16 %08x %u", r.first, static_cast<u16>(r.second)));
            auto bo = get_u8(pv, 18, 9);
            out.push_back(fmt("u64 GetBoolean %08x %d", bo.first, bo.second));
            out.push_back(fmt("u64 GetString %08x", get_ptr(pv, 19).first));
            out.push_back(fmt("u64 GetGuid %08x", vcall(pv, 20, {alloc(16)})));
            q = get_u64(pv, 21, 9);
            out.push_back(fmt("u64 GetDateTime %08x %lld", q.first, static_cast<long long>(q.second)));
            q = get_u64(pv, 22, 9);
            out.push_back(fmt("u64 GetTimeSpan %08x %lld", q.first, static_cast<long long>(q.second)));
            const GuestAddr n = alloc(8), dd = alloc(8);
            (void)memory.write_u32(n, 9);
            out.push_back(fmt("u64 GetUInt8Array %08x %u", vcall(pv, 26, {n, dd}), rd32(n)));
            const GuestAddr ref = qi_ptr(fs, mf_guid(0x6755e376, 0x53bb, 0x568b, 0xa1, 0x1d, 0x17, 0x23, 0x98, 0x68, 0x30, 0x9e));
            auto rv = get_u64(ref, 6);
            out.push_back(fmt("IReference<UInt64> get_Value %08x %llu", rv.first, static_cast<unsigned long long>(rv.second)));
            (void)rel(ref);
            (void)rel(pv);
        }
        (void)rel(fs);
        {
            const GuestAddr pv = qi_ptr(a, pv_iid());
            out.push_back(fmt("guid IsNumericScalar %d", get_u8(pv, 7, 9).second));
            auto gsr = get_hs(pv, 19);
            out.push_back(fmt("guid GetString %08x \"%s\"", gsr.first, gsr.second.c_str()));
            (void)rel(pv);
        }
        (void)rel(a);
        {
            const GuestAddr w = map_lookup(map, kInterlace).second;
            ident("[value u32]", w);
            const GuestAddr pv = qi_ptr(w, pv_iid());
            auto r8 = get_u8(pv, 8, 9);
            out.push_back(fmt("u32 GetUInt8 %08x %u", r8.first, r8.second));
            auto r = get_u32(pv, 9, 9);
            out.push_back(fmt("u32 GetInt16 %08x %d", r.first, static_cast<i16>(r.second)));
            r = get_u32(pv, 11, 9);
            out.push_back(fmt("u32 GetInt32 %08x %d", r.first, static_cast<i32>(r.second)));
            auto q = get_u64(pv, 13, 9);
            out.push_back(fmt("u32 GetInt64 %08x %lld", q.first, static_cast<long long>(q.second)));
            r = get_u32(pv, 15, 0);
            float f;
            std::memcpy(&f, &r.second, 4);
            out.push_back(fmt("u32 GetSingle %08x %g", r.first, f));
            q = get_u64(pv, 16, 0);
            double d;
            std::memcpy(&d, &q.second, 8);
            out.push_back(fmt("u32 GetDouble %08x %g", q.first, d));
            auto bo = get_u8(pv, 18, 9);
            out.push_back(fmt("u32 GetBoolean %08x %d", bo.first, bo.second));
            (void)rel(pv);
            (void)rel(w);
        }
        u32 h = 0;
        u8 rep = 9;
        GuestAddr nv = u32v(3);
        map_insert(map, kInterlace, nv, &h, &rep);
        out.push_back(fmt("Insert existing -> %08x rep %d", h, rep));
        (void)rel(nv);
        {
            std::vector<u64> args;
            push_guid(args, cg(0x77));
            const GuestAddr o = alloc(8);
            (void)marshaler.write_ptr(o, 1);
            args.push_back(o);
            h = vcall(map, 6, args);
            const u64 x = rd_ptr(o);
            out.push_back(fmt("Lookup absent -> %08x %s", h, x == 1 ? "untouched" : x ? "set" : "null"));
        }
        {
            std::vector<u64> args;
            push_guid(args, cg(0x77));
            const GuestAddr o = alloc(8);
            (void)memory.write_u8(o, 9);
            args.push_back(o);
            h = vcall(map, 8, args);
            out.push_back(fmt("HasKey absent -> %08x %d", h, memory.read_u8(o).value()));
        }
        const GuestAddr view = get_ptr(map, 9).second;
        ident("[view]", view);
        const u32 n0 = get_u32(view, 7).second;
        nv = u32v(1);
        map_insert(map, cg(0x78), nv);
        (void)rel(nv);
        const u32 n1 = get_u32(view, 7).second;
        out.push_back(fmt("view size %u then after insert %u", n0, n1));
        out.push_back(fmt("view Lookup new key -> %08x", map_lookup(view, cg(0x78)).first));
        {
            std::vector<u64> args;
            push_guid(args, kSub);
            const GuestAddr o = alloc(8);
            (void)memory.write_u8(o, 9);
            args.push_back(o);
            h = vcall(view, 8, args);
            out.push_back(fmt("view HasKey -> %08x %d", h, memory.read_u8(o).value()));
        }
        {
            const GuestAddr f = alloc(8), s2 = alloc(8);
            (void)marshaler.write_ptr(f, 1);
            (void)marshaler.write_ptr(s2, 1);
            h = vcall(view, 9, {f, s2});
            auto st = [&](GuestAddr p) { const u64 x = rd_ptr(p); return x == 1 ? "untouched" : x ? "set" : "null"; };
            out.push_back(fmt("view Split -> %08x %s %s", h, st(f), st(s2)));
        }
        u32 vh = 0;
        const GuestAddr vit = qi_ptr(view, MfObjectTable::iid(MfIface::WinrtIterable), &vh);
        out.push_back(fmt("view IIterable -> %08x", vh));
        (void)rel(vit);
        (void)rel(view);
        const GuestAddr it = qi_ptr(map, MfObjectTable::iid(MfIface::WinrtIterable));
        GuestAddr cur = get_ptr(it, 6).second;
        ident("[iterator]", cur);
        const GuestAddr kv = get_ptr(cur, 6).second;
        ident("[pair]", kv);
        const GuestAddr kv2 = get_ptr(cur, 6).second;
        out.push_back(fmt("Current twice %s", kv == kv2 ? "same" : "different"));
        (void)rel(kv2);
        {
            const GuestAddr ko = alloc(16);
            (void)vcall(kv, 6, {ko});
            MfGuid k{};
            (void)MfAttributeStore::read_guid(marshaler, ko, k);
            const GuestAddr v1 = get_ptr(kv, 7).second, vv2 = map_lookup(map, k).second;
            out.push_back(fmt("pair value is the map's %s", v1 == vv2 ? "same" : "different"));
            (void)rel(v1);
            (void)rel(vv2);
        }
        (void)rel(kv);
        {
            const GuestAddr arr = alloc(32), got = alloc(8);
            (void)memory.write_u32(got, 99);
            h = vcall(cur, 9, {4, arr, got});
            out.push_back(fmt("GetMany 4 -> %08x %u", h, rd32(got)));
            for (u32 i = 0; i < rd32(got); ++i) (void)rel(static_cast<GuestAddr>(rd_ptr(arr + i * ptr_size())));
            out.push_back(fmt("after GetMany HasCurrent %d", get_u8(cur, 7, 9).second));
            (void)memory.write_u32(got, 99);
            h = vcall(cur, 9, {0, arr, got});
            out.push_back(fmt("GetMany 0 -> %08x %u", h, rd32(got)));
        }
        nv = u32v(1);
        map_insert(map, cg(0x79), nv);
        (void)rel(nv);
        auto hc = get_u8(cur, 7, 9);
        out.push_back(fmt("after insert HasCurrent %08x %d", hc.first, hc.second));
        auto [ich, ip] = get_ptr(cur, 6);
        out.push_back(fmt("after insert Current %08x %s", ich, ip ? "set" : "null"));
        (void)rel(ip);
        auto mn = get_u8(cur, 8, 9);
        out.push_back(fmt("after insert MoveNext %08x %d", mn.first, mn.second));
        (void)rel(cur);
        cur = get_ptr(it, 6).second;
        u32 steps = 0;
        for (bool has = true; has; ++steps) has = get_u8(cur, 8, 0).second != 0;
        out.push_back(fmt("steps to end %u", steps));
        {
            const GuestAddr o = alloc(8);
            (void)marshaler.write_ptr(o, 1);
            h = vcall(cur, 6, {o});
            const u64 x = rd_ptr(o);
            out.push_back(fmt("Current at end %08x %s", h, x == 1 ? "untouched" : x ? "set" : "null"));
        }
        mn = get_u8(cur, 8, 9);
        out.push_back(fmt("MoveNext at end %08x %d", mn.first, mn.second));
        {
            const GuestAddr arr = alloc(16), got = alloc(8);
            (void)memory.write_u32(got, 99);
            h = vcall(cur, 9, {2, arr, got});
            out.push_back(fmt("GetMany at end %08x %u", h, rd32(got)));
        }
        (void)rel(cur);
        (void)rel(it);
        (void)vcall(map, 12);
        const GuestAddr it2 = qi_ptr(map, MfObjectTable::iid(MfIface::WinrtIterable));
        cur = get_ptr(it2, 6).second;
        out.push_back(fmt("empty HasCurrent %d", get_u8(cur, 7, 9).second));
        {
            const GuestAddr o = alloc(8);
            (void)marshaler.write_ptr(o, 1);
            h = vcall(cur, 6, {o});
            const u64 x = rd_ptr(o);
            out.push_back(fmt("empty Current %08x %s", h, x == 1 ? "untouched" : x ? "set" : "null"));
        }
        (void)rel(cur);
        (void)rel(it2);
        // H. Order with many keys.
        auto key = [](int k) {
            return mf_guid(0x5a000000u + static_cast<u32>(k) * 0x01010101u, static_cast<u16>(k * 7), static_cast<u16>(k * 13),
                           static_cast<u8>(k), 1, 2, 3, 4, 5, 6, static_cast<u8>(255 - k));
        };
        for (int k = 0; k < 120; ++k) {
            nv = u32v(static_cast<u32>(k));
            map_insert(map, key(k), nv);
            (void)rel(nv);
            if (k == 7 || k == 16 || k == 17 || k == 30 || k == 38 || k == 39 || k == 60 || k == 119) map_keys(fmt("order %d", k + 1), map);
        }
        for (int k = 0; k < 110; ++k) (void)map_remove(map, key(k));
        map_keys("order after removing 110", map);
        (void)vcall(map, 12);
        for (int k = 0; k < 6; ++k) {
            nv = u32v(static_cast<u32>(k));
            map_insert(map, cg(0x100 + static_cast<u32>(k) * 17), nv);
            (void)rel(nv);
        }
        map_keys("same bin? 6", map);
        for (GuestAddr q : {map, mep, u, t}) (void)rel(q);
    }
    // K. Weak reference.
    {
        const GuestAddr t = make_type(kAudio, fourcc(1));
        const GuestAddr u = p2t(t, iid("IUnknown"));
        const GuestAddr ws = qi_ptr(u, iid("IWeakReferenceSource"));
        auto [wh, wr] = get_ptr(ws, 3);
        out.push_back(fmt("GetWeakReference -> %08x", wh));
        auto resolve = [&](const char* what) {
            const GuestAddr o = alloc(8);
            (void)marshaler.write_ptr(o, 1);
            const u32 h = vcall(wr, 3, {put_guid(iid("IMediaEncodingProperties")), o});
            const GuestAddr x = static_cast<GuestAddr>(rd_ptr(o));
            out.push_back(fmt("Resolve %s -> %08x %s", what, h, x == 1 ? "untouched" : x ? "set" : "null"));
            if (x && x != 1) (void)rel(x);
        };
        resolve("alive");
        (void)rel(ws);
        (void)rel(u);
        resolve("dead");
        (void)rel(wr);
        (void)rel(t);
    }
    expect_rows("mf_m7_winrt_more_probe", "M7 winrt more", [](const std::string& l) {
        return l == "32" || l == "64" || l.rfind("iid ", 0) == 0 || !more_facet_or_collection_row(l);
    });
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfM7MediaProperties, ThirdSectionRowsReplay) {
    // 1. The keys the reverse conversion types (as the probe printed them).
    {
        std::vector<std::pair<std::string, MfGuid>> keys;
        for (const auto& l : Recording::load("mf_m7_winrt_third_probe", is64 ? 64 : 32).section("M7 winrt third")) {
            if (l.rfind("key ", 0) != 0) continue;
            const usize sp = l.find(' ', 4);
            keys.push_back({l.substr(4, sp - 4), parse(l.substr(sp + 1, 38))});
        }
        ASSERT_EQ(keys.size(), 138u);
        FakeValue vg = fv(kString, 0, "Windows.Foundation.IReference`1<String>"), vx = vg;
        vg.s = u"{3231564E-0000-0010-8000-00AA00389B71}";
        vx.s = u"x";
        const std::pair<const char*, GuestAddr> vals[] = {
            {"double 2.5", fake_value(fv(kDouble, 2.5L, "Windows.Foundation.IReference`1<Double>"))},
            {"guid string", fake_value(vg)},
            {"string x", fake_value(vx)},
            {"int32 -1", fake_value(fv(kInt32, -1, "Windows.Foundation.IReference`1<Int32>"))},
            {"uint64", fake_value(fv64(kUInt64, 0x100000002ull, "Windows.Foundation.IReference`1<UInt64>"))}};
        for (const auto& [name, k] : keys) {
            std::string l = fmt("key %s %s:", name.c_str(), gs(k).c_str());
            for (const auto& [vn, v] : vals) {
                const GuestAddr o = activate("audio");
                const GuestAddr map = props_map(o);
                map_insert(map, k, v);
                auto [h, t] = t2p(o);
                l += fmt(" | %s -> %08x", vn, h);
                if (t) {
                    auto item = attrs(t)->get(k);
                    if (item) {
                        l += fmt(" vt %u", item->vt);
                        if (item->vt == kVtUi4) l += fmt(" %u", item->u32v);
                        else if (item->vt == kVtUi8) l += fmt(" 0x%llx", static_cast<unsigned long long>(item->u64v));
                        else if (item->vt == kVtR8) l += fmt(" %g", item->dbl);
                        else if (item->vt == kVtClsid) l += " " + gs(item->guid);
                        else if (item->vt == kVtLpwstr) l += " \"" + narrow(item->str) + "\"";
                    } else {
                        l += " absent";
                    }
                    (void)rel(t);
                }
                (void)rel(map);
                (void)rel(o);
            }
            out.push_back(l);
        }
        for (const auto& [vn, v] : vals) (void)rel(v);
        for (const char16_t* w : {u"{3231564e-0000-0010-8000-00aa00389b71}", u"3231564E-0000-0010-8000-00AA00389B71", u"NV12",
                                  u"{3231564E-0000-0010-8000-00AA00389B71} "}) {
            const GuestAddr o = activate("audio");
            const GuestAddr map = props_map(o);
            FakeValue sv = fv(kString, 0, "Windows.Foundation.IReference`1<String>");
            sv.s = w;
            const GuestAddr v = fake_value(sv);
            map_insert(map, kSub, v);
            (void)rel(v);
            auto [h, t] = t2p(o);
            std::string g = "-";
            if (t) {
                auto item = attrs(t)->get(kSub);
                g = item ? gs(item->guid) : "{00000000-0000-0000-0000-000000000000}";
                (void)rel(t);
            }
            out.push_back(fmt("subtype string \"%s\" -> %08x %s", narrow(w).c_str(), h, g.c_str()));
            (void)rel(map);
            (void)rel(o);
        }
        {
            const GuestAddr o = activate("audio");
            const GuestAddr map = props_map(o);
            u32 hi = 0;
            u8 rep = 9;
            map_insert(map, cg(0x41), 0, &hi, &rep);
            auto [hl, lv] = map_lookup(map, cg(0x41));
            auto [hr, t] = t2p(o);
            const usize c = t ? attrs(t)->items().size() : 99;
            out.push_back(fmt("null value: insert %08x rep %d lookup %08x %s reverse %08x count %zu", hi, rep, hl,
                              lv ? "set" : "null", hr, c));
            (void)rel(t);
            (void)rel(map);
            (void)rel(o);
        }
    }
    // 2. Removal trace.
    {
        const GuestAddr o = activate("container");
        const GuestAddr map = props_map(o);
        (void)vcall(map, 12);
        auto key = [](int k) {
            return mf_guid(0x5a000000u + static_cast<u32>(k) * 0x01010101u, static_cast<u16>(k * 7), static_cast<u16>(k * 13),
                           static_cast<u8>(k), 1, 2, 3, 4, 5, 6, static_cast<u8>(255 - k));
        };
        auto u32v = [&](int k) { return fake_value(fv(kUInt32, k, "Windows.Foundation.IReference`1<UInt32>")); };
        for (int k = 0; k < 120; ++k) {
            const GuestAddr v = u32v(k);
            map_insert(map, key(k), v);
            (void)rel(v);
        }
        const std::set<int> at = {100, 60, 41, 40, 39, 38, 30, 20, 14, 13, 12, 11, 10, 9, 5, 4, 3, 2};
        for (int k = 0; k < 120; ++k) {
            (void)map_remove(map, key(k));
            if (at.count(119 - k)) map_keys(fmt("left %d", 119 - k), map);
        }
        for (int k = 0; k < 50; ++k) {
            const GuestAddr v = u32v(k);
            map_insert(map, key(k), v);
            (void)rel(v);
        }
        (void)vcall(map, 12);
        for (int k = 0; k < 8; ++k) {
            const GuestAddr v = u32v(k);
            map_insert(map, key(k), v);
            (void)rel(v);
        }
        map_keys("after clear 8", map);
        const GuestAddr v = u32v(99);
        map_insert(map, key(2), v);
        (void)rel(v);
        map_keys("after replace key 2", map);
        (void)rel(map);
        (void)rel(o);
    }
    // 3. MF's own value boxes.
    {
        const GuestAddr t = make_type(kVideo, fourcc(0x3231564e));
        attrs(t)->set_u32(marshaler, kAvgBitrate, 300);
        attrs(t)->set_u32(marshaler, kStride, 0xfffffff0u);
        attrs(t)->set_u64(marshaler, kFrameSize, 0x0000000500000006ull);
        attrs(t)->set_u64(marshaler, kFrameRate, 0xffffffffffffffffull);
        set_double(t, cg(0x50), 3.0);
        set_double(t, cg(0x51), -2.5);
        set_double(t, cg(0x52), 1e20);
        set_string(t, cg(0x53), u"7");
        set_string(t, cg(0x54), u"{3231564E-0000-0010-8000-00AA00389B71}");
        set_string(t, cg(0x55), u"true");
        set_string(t, cg(0x56), u"");
        attrs(t)->set_blob(marshaler, cg(0x57), {5, 6});
        attrs(t)->set_blob(marshaler, cg(0x58), {});
        const GuestAddr u = p2t(t, iid("IUnknown"));
        const GuestAddr map = props_map(u);
        const std::pair<const char*, MfGuid> ks[] = {
            {"u32 300", kAvgBitrate}, {"u32 fffffff0", kStride}, {"u64 5:6", kFrameSize}, {"u64 max", kFrameRate},
            {"double 3", cg(0x50)}, {"double -2.5", cg(0x51)}, {"double 1e20", cg(0x52)}, {"string 7", cg(0x53)},
            {"string guid", cg(0x54)}, {"string true", cg(0x55)}, {"string empty", cg(0x56)}, {"blob 2", cg(0x57)},
            {"blob 0", cg(0x58)}, {"guid", kSub}};
        for (const auto& [n, k] : ks) {
            auto [h, v] = map_lookup(map, k);
            const std::string tag = std::string("box ") + n;
            if (h != 0 || !v) {
                out.push_back(fmt("%s lookup %08x", tag.c_str(), h));
                continue;
            }
            ident(tag, v);
            conv_rows(tag, v);
            (void)rel(v);
        }
        (void)rel(map);
        (void)rel(u);
        (void)rel(t);
    }
    // 4. Container subtype key, timed metadata object, image facets, user data, subtype mode.
    const MfGuid kContainerKey = mf_guid(0x150ff23f, 0x4abc, 0x478b, 0xac, 0x4f, 0xe1, 0x91, 0x6f, 0xba, 0x1c, 0xca);
    (void)kContainerKey;
    {
        const GuestAddr o = activate("container");
        GuestAddr mep = 0;
        const GuestAddr map = props_map(o, &mep);
        dump_map("[container new]", map);
        (void)vcall(mep, 8, {mk(u"MPEG4")});
        dump_map("[container MPEG4]", map);
        const u32 h = vcall(mep, 8, {mk(u"{3231564E-0000-0010-8000-00AA00389B71}")});
        out.push_back(fmt("[container] put_Subtype guid string -> %08x", h));
        dump_map("[container guid]", map);
        out.push_back("[container] Subtype \"" + get_hs(mep, 9).second + "\"");
        auto [rh, t] = t2p(o);
        out.push_back(fmt("[container] reverse %08x", rh));
        if (t) {
            dump_attrs("[container] back", t);
            (void)rel(t);
        }
        (void)rel(map);
        (void)rel(mep);
        (void)rel(o);
    }
    {
        const GuestAddr t = make_type(kBinary, cg(1));
        const GuestAddr u = p2t(t, iid("IUnknown"));
        object_rows("[binary]", u);
        ident("[binary]", u);
        GuestAddr mep = 0;
        const GuestAddr map = props_map(u, &mep);
        dump_map("[binary map]", map);
        if (const GuestAddr tm = qi_ptr(u, iid("ITimedMetadataEncodingProperties"))) {
            out.push_back(fmt("[binary] SetFormatUserData -> %08x", vcall(tm, 6, {2, put_bytes({1, 2})})));
            const GuestAddr n = alloc(8), d = alloc(8);
            const u32 gh = vcall(tm, 7, {n, d});
            out.push_back(fmt("[binary] GetFormatUserData -> %08x %u", gh, rd32(n)));
            auto [ch, cp] = get_ptr(tm, 8);
            out.push_back(fmt("[binary] Copy -> %08x %s", ch, cp ? "set" : "null"));
            if (cp) {
                object_rows("[binary copy]", cp);
                (void)rel(cp);
            }
            (void)rel(tm);
        }
        out.push_back(fmt("[binary] put_Subtype NV12 -> %08x", vcall(mep, 8, {mk(u"NV12")})));
        out.push_back(fmt("[binary] put_Subtype Srt -> %08x", vcall(mep, 8, {mk(u"Srt")})));
        dump_map("[binary map after]", map);
        (void)rel(map);
        (void)rel(mep);
        (void)rel(u);
        (void)rel(t);
        const GuestAddr o = activate("timed");
        out.push_back(fmt("[timed activated] %s", o ? "set" : "null"));
        if (o) {
            object_rows("[timed activated]", o);
            (void)rel(o);
        }
    }
    {
        const GuestAddr t = make_type(kImage, kJpeg);
        const GuestAddr u = p2t(t, iid("IUnknown"));
        const GuestAddr ip = qi_ptr(u, iid("IImageEncodingProperties"));
        auto w = get_u32(ip, 7, 9), h = get_u32(ip, 9, 9);
        out.push_back(fmt("[image] no size: Width %08x %u Height %08x %u", w.first, w.second, h.first, h.second));
        (void)vcall(ip, 8, {480});
        const GuestAddr map = props_map(u);
        dump_map("[image put_Height]", map);
        (void)vcall(ip, 6, {640});
        w = get_u32(ip, 7, 9);
        h = get_u32(ip, 9, 9);
        out.push_back(fmt("[image] Width %08x %u Height %08x %u", w.first, w.second, h.first, h.second));
        dump_map("[image put_Width]", map);
        for (GuestAddr q : {map, ip, u, t}) (void)rel(q);
    }
    {
        const GuestAddr t = make_type(kVideo, fourcc(0x34363248));
        const GuestAddr u = p2t(t, iid("IUnknown"));
        const GuestAddr v2 = qi_ptr(u, iid("IVideoEncodingProperties2"));
        GuestAddr mep = 0;
        const GuestAddr map = props_map(u, &mep);
        (void)vcall(v2, 6, {2, put_bytes({1, 2})});
        out.push_back(fmt("[video] SetFormatUserData(0, NULL) -> %08x", vcall(v2, 6, {0, 0})));
        dump_map("[video user data 0]", map);
        {
            const GuestAddr n = alloc(8), d = alloc(8);
            (void)memory.write_u32(n, 9);
            (void)marshaler.write_ptr(d, 1);
            const u32 gh = vcall(v2, 7, {n, d});
            const GuestAddr p = static_cast<GuestAddr>(rd_ptr(d));
            out.push_back(fmt("[video] GetFormatUserData after 0 -> %08x %u %s", gh, rd32(n), p == 1 ? "untouched" : p ? "set" : "null"));
        }
        out.push_back(fmt("[video] SetFormatUserData(2, NULL) -> %08x", vcall(v2, 6, {2, 0})));
        (void)vcall(v2, 8, {5});
        dump_map("[video profile 5]", map);
        (void)vcall(mep, 8, {mk(u"{34363248-0000-0010-8000-00AA00389B71}")});
        out.push_back("[flag] after guid string \"" + get_hs(mep, 9).second + "\"");
        (void)vcall(mep, 8, {mk(u"NV12")});
        out.push_back("[flag] after name \"" + get_hs(mep, 9).second + "\"");
        (void)vcall(mep, 8, {mk(u"{34363248-0000-0010-8000-00AA00389B71}")});
        u32 h = vcall(mep, 8, {mk(u"bogus")});
        out.push_back(fmt("[flag] guid then failed name %08x \"%s\"", h, get_hs(mep, 9).second.c_str()));
        h = vcall(mep, 8, {mk(u"")});
        out.push_back(fmt("[flag] then empty %08x \"%s\"", h, get_hs(mep, 9).second.c_str()));
        FakeValue gv = fv(kGuid, 0, "Windows.Foundation.IReference`1<Guid>");
        gv.g = fourcc(0x3231564e);
        GuestAddr v = fake_value(gv);
        map_insert(map, kSub, v);
        (void)rel(v);
        out.push_back("[flag] then map NV12 \"" + get_hs(mep, 9).second + "\"");
        v = fake_value(fv(kUInt32, 5, "Windows.Foundation.IReference`1<UInt32>"));
        map_insert(map, kSub, v);
        out.push_back("[flag] then map UInt32 " + subtype_of(mep));
        map_insert(map, kMajor, v);
        (void)rel(v);
        auto ty = [&](const char* what) {
            const GuestAddr o = alloc(8);
            (void)marshaler.write_ptr(o, 1);
            const u32 th = vcall(mep, 7, {o});
            const GuestAddr x = static_cast<GuestAddr>(rd_ptr(o));
            out.push_back(fmt("[flag] %s %08x %s", what, th, x == 1 ? "untouched" : x ? ("\"" + hs(x) + "\"").c_str() : "null"));
        };
        ty("Type with major UInt32");
        (void)map_remove(map, kMajor);
        ty("Type without major");
        gv.g = kAudio;
        v = fake_value(gv);
        map_insert(map, kMajor, v);
        (void)rel(v);
        ty("Type with major Audio on a video object");
        for (GuestAddr q : {map, mep, v2, u, t}) (void)rel(q);
    }
    // 5. Views and their iterators.
    {
        const GuestAddr t = make_type(kAudio, fourcc(1));
        const GuestAddr u = p2t(t, iid("IUnknown"));
        const GuestAddr map = props_map(u);
        const GuestAddr view = get_ptr(map, 9).second;
        auto sz = get_u32(view, 7, 9);
        out.push_back(fmt("view size %08x %u", sz.first, sz.second));
        auto [lh, lv] = map_lookup(view, kSub);
        out.push_back(fmt("view Lookup %08x %s", lh, lv ? "set" : "null"));
        auto [mh, mv] = map_lookup(map, kSub);
        (void)mh;
        out.push_back(fmt("view value is the map's %s", lv == mv ? "same" : "different"));
        (void)rel(lv);
        (void)rel(mv);
        {
            std::vector<u64> a;
            push_guid(a, cg(0x77));
            const GuestAddr o = alloc(8);
            (void)marshaler.write_ptr(o, 1);
            a.push_back(o);
            const u32 h = vcall(view, 6, a);
            const GuestAddr x = static_cast<GuestAddr>(rd_ptr(o));
            out.push_back(fmt("view Lookup absent %08x %s", h, x == 1 ? "untouched" : x ? "set" : "null"));
        }
        {
            const GuestAddr f = alloc(8), s2 = alloc(8);
            (void)marshaler.write_ptr(f, 1);
            (void)marshaler.write_ptr(s2, 1);
            const u32 h = vcall(view, 9, {f, s2});
            auto st = [&](GuestAddr p) { const u64 x = rd_ptr(p); return x == 1 ? "untouched" : x ? "set" : "null"; };
            out.push_back(fmt("view Split %08x %s %s", h, st(f), st(s2)));
        }
        const GuestAddr vit = qi_ptr(view, MfObjectTable::iid(MfIface::WinrtIterable));
        auto [fh, cur] = get_ptr(vit, 6);
        out.push_back(fmt("view First %08x", fh));
        ident("[view iterator]", cur);
        const GuestAddr view2 = get_ptr(map, 9).second;
        out.push_back(fmt("GetView twice %s", view == view2 ? "same" : "different"));
        (void)rel(view2);
        auto u32v = [&](u32 k) { return fake_value(fv(kUInt32, k, "Windows.Foundation.IReference`1<UInt32>")); };
        GuestAddr v = u32v(1);
        map_insert(map, kSub, v);
        (void)rel(v);
        sz = get_u32(view, 7, 9);
        out.push_back(fmt("view size after replace %08x %u", sz.first, sz.second));
        auto mn = get_u8(cur, 8, 9);
        out.push_back(fmt("view iterator MoveNext after replace %08x %d", mn.first, mn.second));
        v = u32v(1);
        map_insert(map, cg(0x79), v);
        (void)rel(v);
        sz = get_u32(view, 7, 9);
        out.push_back(fmt("view size after insert %08x %u", sz.first, sz.second));
        mn = get_u8(cur, 8, 9);
        out.push_back(fmt("view iterator MoveNext after insert %08x %d", mn.first, mn.second));
        auto [f2h, c2] = get_ptr(vit, 6);
        out.push_back(fmt("view First after insert %08x %s", f2h, c2 ? "set" : "null"));
        (void)rel(c2);
        (void)map_remove(map, cg(0x79));
        sz = get_u32(view, 7, 9);
        out.push_back(fmt("view size after remove %08x %u", sz.first, sz.second));
        (void)rel(cur);
        (void)rel(vit);
        (void)rel(view);
        const GuestAddr it = qi_ptr(map, MfObjectTable::iid(MfIface::WinrtIterable));
        cur = get_ptr(it, 6).second;
        v = u32v(2);
        map_insert(map, kSub, v);
        (void)rel(v);
        mn = get_u8(cur, 8, 9);
        out.push_back(fmt("map iterator MoveNext after replace %08x %d", mn.first, mn.second));
        (void)rel(cur);
        cur = get_ptr(it, 6).second;
        out.push_back(fmt("Remove absent %08x", map_remove(map, cg(0x77))));
        mn = get_u8(cur, 8, 9);
        out.push_back(fmt("map iterator MoveNext after failed remove %08x %d", mn.first, mn.second));
        (void)rel(cur);
        cur = get_ptr(it, 6).second;
        {
            u32 hi = 0;
            u8 rep = 9;
            map_insert(map, cg(0x7a), 0, &hi, &rep);
            out.push_back(fmt("Insert null value %08x rep %d", hi, rep));
        }
        mn = get_u8(cur, 8, 9);
        out.push_back(fmt("map iterator MoveNext after insert %08x %d", mn.first, mn.second));
        (void)rel(cur);
        out.push_back(fmt("size %u", get_u32(map, 7).second));
        for (GuestAddr q : {it, map, u, t}) (void)rel(q);
    }
    expect_rows("mf_m7_winrt_third_probe", "M7 winrt third", [](const std::string& l) { return l == "32" || l == "64"; });
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfM7MediaProperties, FourthSectionRowsReplay) {
    const MfGuid kContainerKey = mf_guid(0x150ff23f, 0x4abc, 0x478b, 0xac, 0x4f, 0xe1, 0x91, 0x6f, 0xba, 0x1c, 0xca);
    // a. container and timed-metadata names.
    {
        const char16_t* names[] = {u"Asf", u"Avi", u"Mpeg2", u"Mp3", u"Mpeg4", u"Wave", u"AacAdts", u"Flac", u"MPEG4", u"mpeg4",
                                   u"Pgs", u"Srt", u"Ssa", u"VobSub", u"", u"NV12"};
        for (int k = 0; k < 2; ++k) {
            for (auto w : names) {
                const GuestAddr o = activate(k ? "timed" : "container");
                GuestAddr mep = 0;
                const GuestAddr map = props_map(o, &mep);
                const u32 h = vcall(mep, 8, {mk(w)});
                const std::string g = guid_at(map, k ? kSub : kContainerKey);
                const u32 n = get_u32(map, 7).second;
                out.push_back(fmt("%s put \"%s\" -> %08x key %s get %s size %u", k ? "timed" : "container",
                                  narrow(w).c_str(), h, g.c_str(), subtype_of(mep).c_str(), n));
                (void)rel(map);
                (void)rel(mep);
                (void)rel(o);
            }
        }
    }
    // b/c. Subtype getters.
    {
        const char* kn[] = {"video", "audio", "image", "container", "timed"};
        for (int k = 0; k < 5; ++k) {
            const MfGuid key = k == 3 ? kContainerKey : kSub;
            const GuestAddr o = activate(kn[k]);
            GuestAddr mep = 0;
            const GuestAddr map = props_map(o, &mep);
            auto put = [&](FakeValue v) {
                const GuestAddr x = fake_value(std::move(v));
                map_insert(map, key, x);
                (void)rel(x);
            };
            out.push_back(fmt("%s fresh %s", kn[k], subtype_of(mep).c_str()));
            put(fv(kUInt32, 5, "Windows.Foundation.IReference`1<UInt32>"));
            out.push_back(fmt("%s u32 value %s", kn[k], subtype_of(mep).c_str()));
            FakeValue sv = fv(kString, 0, "Windows.Foundation.IReference`1<String>");
            sv.s = u"NV12";
            put(sv);
            out.push_back(fmt("%s string value %s", kn[k], subtype_of(mep).c_str()));
            auto pg = [&](const MfGuid& g) {
                FakeValue v = fv(kGuid, 0, "Windows.Foundation.IReference`1<Guid>");
                v.g = g;
                put(v);
            };
            pg(cg(0x60));
            out.push_back(fmt("%s unknown guid %s", kn[k], subtype_of(mep).c_str()));
            pg(fourcc(0x3231564e));
            out.push_back(fmt("%s NV12 guid %s", kn[k], subtype_of(mep).c_str()));
            pg(fourcc(1));
            out.push_back(fmt("%s PCM guid %s", kn[k], subtype_of(mep).c_str()));
            pg(kMpeg4Container);
            out.push_back(fmt("%s MPEG4 container guid %s", kn[k], subtype_of(mep).c_str()));
            const u32 h = vcall(mep, 8, {mk(u"{3231564E-0000-0010-8000-00AA00389B71}")});
            out.push_back(fmt("%s put guid string -> %08x %s", kn[k], h, subtype_of(mep).c_str()));
            pg(fourcc(1));
            out.push_back(fmt("%s flag then PCM guid %s", kn[k], subtype_of(mep).c_str()));
            put(fv(kUInt32, 5, "Windows.Foundation.IReference`1<UInt32>"));
            out.push_back(fmt("%s flag then u32 %s", kn[k], subtype_of(mep).c_str()));
            (void)map_remove(map, key);
            out.push_back(fmt("%s flag then absent %s", kn[k], subtype_of(mep).c_str()));
            (void)rel(map);
            (void)rel(mep);
            (void)rel(o);
        }
    }
    // g/h. Facet getters over mistyped values.
    {
        const MfGuid k3d = mf_guid(0x5315d8a0, 0x87c5, 0x4697, 0xb7, 0x93, 0x66, 0x06, 0xc6, 0x7c, 0x04, 0x9b);
        const MfGuid kSph = mf_guid(0x4a8fc407, 0x6ea1, 0x46c8, 0xb5, 0x67, 0x69, 0x71, 0xd4, 0xa1, 0x39, 0xc3);
        const MfGuid kSpatial = mf_guid(0x6842f6e7, 0xd43e, 0x4ebb, 0x9c, 0x9c, 0xc9, 0x6f, 0x41, 0x78, 0x48, 0x63);
        FakeValue sv = fv(kString, 0, "Windows.Foundation.IReference`1<String>");
        sv.s = u"5";
        struct V {
            const char* n;
            FakeValue v;
        } vals[] = {{"double 5.5", fv(kDouble, 5.5L, "Windows.Foundation.IReference`1<Double>")},
                    {"string", sv},
                    {"int32 -7", fv(kInt32, -7, "Windows.Foundation.IReference`1<Int32>")},
                    {"u64 3:4", fv64(kUInt64, 0x0000000300000004ull, "Windows.Foundation.IReference`1<UInt64>")},
                    {"u32 9", fv(kUInt32, 9, "Windows.Foundation.IReference`1<UInt32>")}};
        for (auto& e : vals) {
            const GuestAddr x = fake_value(e.v);
            GuestAddr o = activate("video");
            GuestAddr map = props_map(o);
            for (const MfGuid& k : {kAvgBitrate, kFrameSize, kFrameRate, kProfile, k3d, kSph, kUserData}) map_insert(map, k, x);
            const GuestAddr vp = qi_ptr(o, iid("IVideoEncodingProperties"));
            const GuestAddr v2 = qi_ptr(o, iid("IVideoEncodingProperties2"));
            const GuestAddr v3 = qi_ptr(o, iid("IVideoEncodingProperties3"));
            const GuestAddr v4 = qi_ptr(o, iid("IVideoEncodingProperties4"));
            auto b = get_u32(vp, 7, 77), w = get_u32(vp, 9, 77), h = get_u32(vp, 11, 77);
            std::string l = fmt("video %s Bitrate %08x %u Width %08x %u Height %08x %u", e.n, b.first, b.second, w.first,
                                w.second, h.first, h.second);
            auto [rh, r] = get_ptr(vp, 12);
            auto nu = get_u32(r, 7, 77), de = get_u32(r, 9, 77);
            l += fmt(" FrameRate %08x %08x %u %08x %u", rh, nu.first, nu.second, de.first, de.second);
            l += fmt(" put_Numerator %08x", vcall(r, 6, {8}));
            (void)rel(r);
            auto pid = get_u32(v2, 9, 77);
            l += fmt(" ProfileId %08x %d", pid.first, static_cast<i32>(pid.second));
            auto st = get_u32(v3, 6, 77);
            l += fmt(" Stereo %08x %d", st.first, static_cast<int>(st.second));
            auto sp = get_u32(v4, 6, 77);
            l += fmt(" Spherical %08x %d", sp.first, static_cast<int>(sp.second));
            const GuestAddr n = alloc(8), d = alloc(8);
            (void)memory.write_u32(n, 77);
            (void)marshaler.write_ptr(d, 1);
            const u32 uh = vcall(v2, 7, {n, d});
            l += fmt(" UserData %08x %u %s", uh, rd32(n), rd_ptr(d) == 1 ? "untouched" : rd_ptr(d) ? "set" : "null");
            out.push_back(l);
            const u32 pw = vcall(vp, 8, {11});
            auto hh = get_u32(vp, 11, 77);
            out.push_back(fmt("video %s put_Width -> %08x then Height %08x %u", e.n, pw, hh.first, hh.second));
            for (GuestAddr q : {vp, v2, v3, v4, map, o}) (void)rel(q);
            o = activate("audio");
            map = props_map(o);
            for (const MfGuid& k : {kAvgBytes, kRate, kBits, kSpatial}) map_insert(map, k, x);
            const GuestAddr ap = qi_ptr(o, iid("IAudioEncodingProperties"));
            const GuestAddr a2 = qi_ptr(o, iid("IAudioEncodingProperties2"));
            auto ab = get_u32(ap, 7, 77), sr = get_u32(ap, 11, 77), bp = get_u32(ap, 13, 77);
            auto is = get_u8(a2, 6, 77);
            out.push_back(fmt("audio %s Bitrate %08x %u SampleRate %08x %u BitsPerSample %08x %u IsSpatial %08x %d", e.n,
                              ab.first, ab.second, sr.first, sr.second, bp.first, bp.second, is.first, is.second));
            for (GuestAddr q : {ap, a2, map, o}) (void)rel(q);
            o = activate("image");
            map = props_map(o);
            map_insert(map, kFrameSize, x);
            const GuestAddr ip = qi_ptr(o, iid("IImageEncodingProperties"));
            auto iw = get_u32(ip, 7, 77), ih = get_u32(ip, 9, 77);
            out.push_back(fmt("image %s Width %08x %u Height %08x %u", e.n, iw.first, iw.second, ih.first, ih.second));
            for (GuestAddr q : {ip, map, o, x}) (void)rel(q);
        }
        const GuestAddr o = activate("audio");
        const GuestAddr ap = qi_ptr(o, iid("IAudioEncodingProperties"));
        const GuestAddr map = props_map(o);
        for (u32 b : {15u, 16u, 0xffffffffu}) {
            (void)vcall(ap, 6, {b});
            const u32 a = get_u32(ap, 7, 77).second;
            auto [lh, v] = map_lookup(map, kAvgBytes);
            (void)lh;
            u32 raw = 0;
            if (v) {
                const GuestAddr pv = qi_ptr(v, pv_iid());
                raw = get_u32(pv, 12).second;
                (void)rel(pv);
                (void)rel(v);
            }
            out.push_back(fmt("audio put_Bitrate %u -> bytes %u get %u", b, raw, a));
        }
        const GuestAddr x = fake_value(fv(kUInt32, 0x40000000u, "Windows.Foundation.IReference`1<UInt32>"));
        map_insert(map, kAvgBytes, x);
        (void)rel(x);
        auto br = get_u32(ap, 7, 77);
        out.push_back(fmt("audio bytes 0x40000000 -> Bitrate %08x %u", br.first, br.second));
        for (GuestAddr q : {map, ap, o}) (void)rel(q);
    }
    expect_rows("mf_m7_winrt_fourth_probe", "M7 winrt fourth", [](const std::string& l) { return l == "32" || l == "64"; });
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

TEST_P(MfM7MediaProperties, FifthSectionAudioSettersReplay) {
    const char* names[] = {"Bitrate", "ChannelCount", "SampleRate", "BitsPerSample"};
    std::vector<std::vector<std::pair<int, u32>>> seqs = {
        {{0, 128001}}, {{1, 6}}, {{2, 44100}}, {{3, 24}},
        {{1, 6}, {3, 24}}, {{3, 24}, {1, 6}}, {{1, 2}, {3, 16}, {2, 48000}}, {{3, 16}, {2, 48000}},
        {{2, 48000}, {1, 2}}, {{1, 2}, {2, 48000}, {3, 16}, {0, 7}},
    };
    for (u32 c = 0; c <= 12; ++c) seqs.push_back({{1, c}});
    for (u32 c : {1u, 2u, 3u, 8u}) seqs.push_back({{3, 16}, {1, c}});
    for (u32 b : {0u, 1u, 7u, 8u, 12u, 20u, 32u, 33u}) seqs.push_back({{1, 2}, {3, b}});
    seqs.push_back({{1, 0xffffffffu}, {3, 16}});
    seqs.push_back({{1, 2}, {3, 0xfffffff0u}});
    const char* kinds[] = {"activated", "PCM", "Float", "AAC"};
    const MfGuid subs[] = {MfGuid{}, fourcc(1), fourcc(3), fourcc(0x1610)};
    for (int k = 0; k < 4; ++k) {
        for (const auto& seq : seqs) {
            GuestAddr u = 0;
            if (k == 0) {
                u = activate("audio");
            } else {
                const GuestAddr t = make_type(kAudio, subs[k]);
                u = p2t(t, iid("IUnknown"));
                (void)rel(t);
            }
            const GuestAddr ap = qi_ptr(u, iid("IAudioEncodingProperties"));
            const GuestAddr map = props_map(u);
            std::string tag = std::string("[") + kinds[k];
            for (const auto& [w, v] : seq) tag += fmt(" %s %u", names[w], v);
            tag += "]";
            for (const auto& [w, v] : seq) {
                const u32 h = vcall(ap, 6 + 2 * static_cast<u32>(w), {v});
                if (h) out.push_back(fmt("%s %s -> %08x", tag.c_str(), names[w], h));
            }
            dump_map(tag, map);
            for (GuestAddr q : {map, ap, u}) (void)rel(q);
        }
    }
    {
        const GuestAddr u = activate("audio");
        const GuestAddr ap = qi_ptr(u, iid("IAudioEncodingProperties"));
        const GuestAddr map = props_map(u);
        const GuestAddr v = fake_value(fv(kDouble, 2.5L, "Windows.Foundation.IReference`1<Double>"));
        map_insert(map, kChannels, v);
        (void)rel(v);
        out.push_back(fmt("[mistyped channels] put_BitsPerSample 16 -> %08x", vcall(ap, 12, {16})));
        dump_map("[mistyped channels]", map);
        for (GuestAddr q : {map, ap, u}) (void)rel(q);
    }
    expect_rows("mf_m7_winrt_fifth_probe", "M7 winrt fifth", [](const std::string& l) { return l == "32" || l == "64"; });
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

INSTANTIATE_TEST_SUITE_P(Bitness, MfM7MediaProperties, ::testing::Values(false, true),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

// The HSTRING services production installs (install_combase_hstring_services,
// the call run_callbacks_media.cpp makes) over Vitreo's own combase
// (CombaseManager's WindowsCreateString / WindowsGetStringRawBuffer /
// WindowsDeleteString / WindowsDuplicateString handlers), instead of the
// fake strings the replay tests use.
class MfM7MediaPropertiesCombase : public MfM7MediaProperties {
protected:
    struct Call {
        std::string name;
        u64 arg0{0};
        u64 ret{0};
        GuestAddr created{0};  ///< WindowsCreateString / WindowsDuplicateString out
    };
    void SetUp() override {
        MfM7MediaProperties::SetUp();
        if (HasFatalFailure()) return;
        // combase maps its storage once every method thunk is known (the
        // registry gives them in production); these addresses are never called.
        std::array<GuestAddr, CombaseManager::kMethodThunks> thunk_addrs{};
        for (usize i = 0; i < thunk_addrs.size(); ++i) thunk_addrs[i] = THUNK_BASE + 0x10000 + i * 16;
        combase.set_method_thunks(thunk_addrs);
        combase.set_external_factory([this](Marshaler& m, std::u16string_view cls, GuestAddr riid, GuestAddr out) {
            return mf_get_media_properties_factory(mgr, m, cls, riid, out);
        });
        install_combase_hstring_services(
            rt().services, [this](const char* dll, const char* name, const std::vector<u64>& a, u64& ret) -> bool {
                return call_combase(dll, name, a, ret);
            });
    }
    bool call_combase(const char* dll, const char* name, const std::vector<u64>& a, u64& ret) {
        {
                if (std::string(dll) != "combase.dll") return false;
                const std::string n = name;
                void (CombaseManager::*fn)(Marshaler&) = nullptr;
                if (n == "WindowsCreateString") fn = &CombaseManager::impl_WindowsCreateString;
                else if (n == "WindowsGetStringRawBuffer") fn = &CombaseManager::impl_WindowsGetStringRawBuffer;
                else if (n == "WindowsDeleteString") fn = &CombaseManager::impl_WindowsDeleteString;
                else if (n == "WindowsDuplicateString") fn = &CombaseManager::impl_WindowsDuplicateString;
                else if (n == "RoGetActivationFactory") fn = &CombaseManager::impl_RoGetActivationFactory;
                if (fn == nullptr) return false;
                if (stack == 0) stack = alloc(0x1000);
                cpu::CpuState c;
                if (is64) c.init_long_mode(); else c.init_protected_mode();
                c.gpr.rsp = stack + 0xE00;
                place_args_on(c, a);
                Marshaler tm(memory);
                tm.attach_cpu(c);
                (combase.*fn)(tm);
                ret = is64 ? c.gpr.rax : (c.gpr.rax & 0xFFFFFFFFu);
                if (n == "RoGetActivationFactory") return true;  // not logged (the HSTRING rows count strings)
                Call k{n, a.empty() ? 0 : a[0], ret, 0};
                const usize out_arg = n == "WindowsCreateString" ? 2 : n == "WindowsDuplicateString" ? 1 : 0;
                if (out_arg != 0) k.created = static_cast<GuestAddr>(rd_ptr(static_cast<GuestAddr>(a[out_arg])));
                log.push_back(k);
                return true;
        }
    }
    /// RoGetActivationFactory through Vitreo's combase, with mfplat's
    /// runtime classes routed as production routes them at M7.
    GuestAddr factory(const std::string& cls, const MfGuid& riid, u32* hr_out = nullptr) override {
        const GuestAddr h = mk(std::u16string(cls.begin(), cls.end()));
        const GuestAddr o = out_ptr();
        const u64 ret = combase_call("RoGetActivationFactory", {h, put_guid(riid), o});
        rt().services.delete_hstring(marshaler, h);
        if (hr_out) *hr_out = static_cast<u32>(ret);
        return static_cast<u32>(ret) == 0 ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
    }
    /// The probe's compact_items(): " <key Data1>=<value>" per item in map order.
    std::string compact_items(GuestAddr o) {
        std::string l;
        const GuestAddr mep = qi_ptr(o, iid("IMediaEncodingProperties"));
        const GuestAddr map = get_ptr(mep, 6).second;
        const GuestAddr it = qi_ptr(map, MfObjectTable::iid(MfIface::WinrtIterable));
        const GuestAddr cur = get_ptr(it, 6).second;
        while (get_u8(cur, 7, 0).second) {
            const GuestAddr kv = get_ptr(cur, 6).second;
            const GuestAddr ko = alloc(16);
            (void)vcall(kv, 6, {ko});
            MfGuid k{};
            (void)MfAttributeStore::read_guid(marshaler, ko, k);
            const GuestAddr v = get_ptr(kv, 7).second;
            l += fmt(" %08x=", k.data1);
            const GuestAddr pv = qi_ptr(v, pv_iid());
            const u32 t = pv ? get_u32(pv, 6).second : 0;
            if (t == kUInt32) {
                l += fmt("%u", get_u32(pv, 12).second);
            } else if (t == kUInt64) {
                l += fmt("q%llx", static_cast<unsigned long long>(get_u64(pv, 14).second));
            } else if (t == kGuid) {
                const GuestAddr g = alloc(16);
                (void)vcall(pv, 20, {g});
                MfGuid x{};
                (void)MfAttributeStore::read_guid(marshaler, g, x);
                l += fmt("g%08x", x.data1);
            } else if (t == kUInt8Array) {
                const GuestAddr n = alloc(8), d = alloc(8);
                (void)vcall(pv, 26, {n, d});
                l += "b";
                const GuestAddr data = static_cast<GuestAddr>(rd_ptr(d));
                for (u32 i = 0; i < rd32(n); ++i) l += fmt("%02x", memory.read_u8(data + i).value());
                rt().task_free(data);
            } else {
                l += fmt("t%d", static_cast<int>(t));
            }
            (void)rel(pv);
            (void)rel(v);
            (void)rel(kv);
            (void)get_u8(cur, 8, 0);
        }
        for (GuestAddr q : {cur, it, map, mep}) (void)rel(q);
        return l;
    }
    u64 combase_call(const std::string& name, const std::vector<u64>& args) {
        u64 r = 0;
        EXPECT_TRUE(call_combase("combase.dll", name.c_str(), args, r)) << name;
        return r;
    }
    usize count(const std::string& n) const {
        usize k = 0;
        for (const auto& c : log) k += c.name == n;
        return k;
    }
    /// The HSTRING combase still owns at @p h (its heap block is live).
    bool live(GuestAddr h) { return heap.heap_size(heap.get_process_heap(), 0, h) != ~0ULL; }

    VirtualMemoryManager vmm{memory};
    HandleTable handles;
    HeapManager heap{vmm, memory, handles};
    CombaseManager combase{memory, heap, WinrtGlobalizationPreferences{}};
    GuestAddr stack{0};
    std::vector<Call> log;
};

TEST_P(MfM7MediaPropertiesCombase, ProductionHstringServicesRunOnCombase) {
    const GuestAddr t = make_type(kVideo, fourcc(0x3231564e));  // NV12
    const GuestAddr u = p2t(t, iid("IInspectable"));
    ASSERT_NE(u, 0u);

    // GetRuntimeClassName: a combase HSTRING the caller owns.
    auto [hr, name] = get_ptr(u, 4);
    ASSERT_EQ(hr, 0u);
    ASSERT_NE(name, 0u);
    ASSERT_EQ(count("WindowsCreateString"), 1u);
    EXPECT_EQ(log.back().created, name);
    EXPECT_EQ(log.back().ret, 0u);
    EXPECT_EQ(hs(name), "Windows.Media.MediaProperties.VideoEncodingProperties");
    EXPECT_EQ(count("WindowsGetStringRawBuffer"), 1u);
    EXPECT_TRUE(live(name));
    rt().services.delete_hstring(marshaler, name);
    EXPECT_EQ(log.back().name, "WindowsDeleteString");
    EXPECT_EQ(log.back().ret, 0u);
    EXPECT_FALSE(live(name));

    // get_Subtype: the subtype's name, then the NULL HSTRING (no combase
    // call) once the subtype is gone.
    const GuestAddr mep = qi_ptr(u, iid("IMediaEncodingProperties"));
    ASSERT_NE(mep, 0u);
    auto [shr, sub] = get_ptr(mep, 9);
    ASSERT_EQ(shr, 0u);
    EXPECT_EQ(hs(sub), "NV12");
    rt().services.delete_hstring(marshaler, sub);
    EXPECT_FALSE(live(sub));
    const GuestAddr map = props_map(u);
    ASSERT_EQ(map_remove(map, kSub), 0u);
    const usize creates = count("WindowsCreateString");
    const GuestAddr o = alloc(8);
    (void)marshaler.write_ptr(o, 1);
    EXPECT_EQ(vcall(mep, 9, {o}), 0u);
    EXPECT_EQ(rd_ptr(o), 0u);
    EXPECT_EQ(count("WindowsCreateString"), creates);
    EXPECT_EQ(hs(0), "");

    // IReference<String> (an IPropertyValue whose GetString makes a combase
    // HSTRING) through MFCreateMediaTypeFromProperties: the name is read
    // and the string released.
    FakeValue sv = fv(kString, 0, "Windows.Foundation.PropertyValue");
    sv.s = u"YUY2";
    const GuestAddr v = fake_value(sv);
    u32 ih = 1;
    map_insert(map, kSub, v, &ih);
    EXPECT_EQ(ih, 0u);
    const usize before = log.size();
    auto [thr, back] = t2p(u);
    ASSERT_EQ(thr, 0u);
    ASSERT_NE(back, 0u);
    GuestAddr got = 0;
    for (usize i = before; i < log.size(); ++i)
        if (log[i].name == "WindowsCreateString") got = log[i].created;
    ASSERT_NE(got, 0u);
    bool deleted = false;
    for (usize i = before; i < log.size(); ++i)
        if (log[i].name == "WindowsDeleteString" && log[i].arg0 == got) deleted = log[i].ret == 0;
    EXPECT_TRUE(deleted);
    EXPECT_FALSE(live(got));
    u32 rhr = 0;
    auto items = MfAttributeStore::read_any(rt(), marshaler, back, rhr);
    ASSERT_TRUE(items.has_value());
    bool yuy2 = false;
    for (const auto& it : *items)
        if (it.key == kSub) yuy2 = it.guid == fourcc(0x32595559);
    EXPECT_TRUE(yuy2);

    (void)rel(back);
    (void)rel(map);
    (void)rel(mep);
    (void)rel(u);
    (void)rel(t);
}

// mf_m7_winrt_sixth_probe: every runtime class's factory through combase
// (RoGetActivationFactory as each interface, identity, ActivateInstance),
// every static factory method's object, the profile ids and IsNumericScalar.
// MediaEncodingProfile is not one of mfplat's classes (combase refuses it,
// REGDB_E_CLASSNOTREG): its rows are skipped.
TEST_P(MfM7MediaPropertiesCombase, SixthSectionFactoriesReplay) {
    std::vector<std::pair<std::string, MfGuid>> st;
    for (const auto& l : Recording::load("mf_m7_winrt_sixth_probe", 64).section("M7 winrt sixth")) {
        if (l.rfind("iid ", 0) != 0) continue;
        const usize sp = l.rfind(' ');
        st.push_back({l.substr(4, sp - 4), parse(l.substr(sp + 1))});
    }
    ASSERT_EQ(st.size(), 28u);
    const char* classes[] = {"VideoEncodingProperties", "AudioEncodingProperties", "ImageEncodingProperties",
                             "ContainerEncodingProperties", "TimedMetadataEncodingProperties", "MediaPropertySet",
                             "MediaEncodingSubtypes", "H264ProfileIds", "HevcProfileIds", "Mpeg2ProfileIds",
                             "Vp9ProfileIds", "Av1ProfileIds", "MediaEncodingProfile", "MediaRatio"};
    const std::string ns = "Windows.Media.MediaProperties.";
    const MfGuid kAf = MfObjectTable::iid(MfIface::ActivationFactory);
    for (const char* c : classes) {
        const std::string tag = fmt("[factory %s]", c);
        for (const auto& [n, g] : st) {
            u32 hr = 0;
            const GuestAddr f = factory(ns + c, g, &hr);
            out.push_back(fmt("%s RoGetActivationFactory %s -> %08x %s", tag.c_str(), n.c_str(), hr, f ? "set" : "null"));
            (void)rel(f);
        }
        const GuestAddr af = factory(ns + c, kAf);
        if (!af) continue;
        const GuestAddr af2 = factory(ns + c, kAf);
        out.push_back(fmt("%s twice %s", tag.c_str(), af == af2 ? "same" : "different"));
        (void)rel(af2);
        {
            const GuestAddr o = alloc(8);
            (void)marshaler.write_ptr(o, 0);
            const u32 h = vcall(af, 4, {o});
            out.push_back(fmt("%s class %08x \"%s\"", tag.c_str(), h, hs(static_cast<GuestAddr>(rd_ptr(o))).c_str()));
        }
        auto tl = get_u32(af, 5, 9);
        out.push_back(fmt("%s trust %08x %d", tag.c_str(), tl.first, static_cast<int>(tl.second)));
        {
            const GuestAddr n = alloc(8), arr = alloc(8);
            const u32 ih = vcall(af, 3, {n, arr});
            std::string l = fmt("%s iids %08x %u", tag.c_str(), ih, rd32(n));
            for (u32 i = 0; i < rd32(n); ++i) {
                MfGuid g{};
                (void)MfAttributeStore::read_guid(marshaler, static_cast<GuestAddr>(rd_ptr(arr)) + 16 * i, g);
                l += " " + gs(g);
            }
            out.push_back(l);
        }
        for (const auto& [n, g] : st) {
            u32 qh = 0;
            const GuestAddr p = qi_ptr(af, g, &qh);
            out.push_back(fmt("%s QI %s -> %08x", tag.c_str(), n.c_str(), qh));
            (void)rel(p);
        }
        // The NULL out faults on Windows for these factories (deviation: E_POINTER here).
        const std::string sc = c;
        const bool faults = sc == "MediaPropertySet" || sc == "MediaEncodingSubtypes" || sc.find("ProfileIds") != std::string::npos;
        const u32 nh = vcall(af, 6, {0});
        if (faults) {
            EXPECT_EQ(nh, 0x80004003u) << c;
            out.push_back(tag + " ActivateInstance(NULL) faults");
        } else {
            out.push_back(fmt("%s ActivateInstance(NULL) -> %08x", tag.c_str(), nh));
        }
        const GuestAddr o = alloc(8);
        (void)marshaler.write_ptr(o, 0);
        const u32 h = vcall(af, 6, {o});
        const GuestAddr obj = static_cast<GuestAddr>(rd_ptr(o));
        out.push_back(fmt("%s ActivateInstance -> %08x %s", tag.c_str(), h, obj ? "set" : "null"));
        if (obj) {
            const GuestAddr o2 = alloc(8);
            (void)vcall(af, 6, {o2});
            out.push_back(fmt("%s ActivateInstance twice %s", tag.c_str(), rd_ptr(o2) == obj ? "same" : "different"));
            (void)rel(static_cast<GuestAddr>(rd_ptr(o2)));
            object_rows(fmt("[activated %s]", c), obj);
            (void)rel(obj);
        }
        (void)rel(af);
    }
    auto created = [&](const std::string& tag, u32 hr, GuestAddr o) {
        out.push_back(fmt("%s -> %08x %s", tag.c_str(), hr, o ? "set" : "null"));
        if (o) {
            object_rows(tag, o);
            (void)rel(o);
        }
    };
    auto statics = [&](const char* c, const char* n) {
        for (const auto& [name, g] : st)
            if (name == n) return factory(ns + c, g);
        ADD_FAILURE() << n;
        return GuestAddr{0};
    };
    auto create = [&](GuestAddr f, u32 slot, std::vector<u64> args, const std::string& tag) {
        const GuestAddr o = alloc(8);
        (void)marshaler.write_ptr(o, 0);
        args.push_back(o);
        const u32 hr = vcall(f, slot, args);
        created(tag, hr, static_cast<GuestAddr>(rd_ptr(o)));
    };
    {
        const GuestAddr vs = statics("VideoEncodingProperties", "IVideoEncodingPropertiesStatics");
        create(vs, 6, {}, "[CreateH264]");
        create(vs, 7, {}, "[CreateMpeg2]");
        out.push_back(fmt("[CreateH264(NULL)] -> %08x", vcall(vs, 6, {0})));
        for (const char* sn : {"NV12", "ARGB32", "RGB32", "YUY2", "H264", "nv12", "bogus",
                               "{3231564e-0000-0010-8000-00aa00389b71}", ""}) {
            const std::string sv = sn;
            const GuestAddr h = mk(std::u16string(sv.begin(), sv.end()));
            for (u32 wh : {0u, 640u}) create(vs, 8, {h, wh, wh ? 480u : 0u}, fmt("[CreateUncompressed \"%s\" %u]", sn, wh));
            rt().services.delete_hstring(marshaler, h);
        }
        out.push_back(fmt("[CreateUncompressed NULL out] -> %08x", vcall(vs, 8, {0, 1, 1, 0})));
        (void)rel(vs);
        const GuestAddr vs2 = statics("VideoEncodingProperties", "IVideoEncodingPropertiesStatics2");
        create(vs2, 6, {}, "[CreateHevc]");
        (void)rel(vs2);
        const GuestAddr vs3 = statics("VideoEncodingProperties", "IVideoEncodingPropertiesStatics3");
        create(vs3, 6, {}, "[CreateVp9]");
        create(vs3, 7, {}, "[CreateAv1]");
        (void)rel(vs3);
    }
    {
        const GuestAddr as = statics("AudioEncodingProperties", "IAudioEncodingPropertiesStatics");
        const u32 args[][3] = {{44100, 2, 128000}, {48000, 6, 16}, {0, 0, 0}, {8000, 1, 24}, {96000, 8, 32}, {22050, 3, 7}};
        const char* names[] = {"CreateAac", "CreateAacAdts", "CreateMp3", "CreatePcm", "CreateWma"};
        for (u32 k = 0; k < 5; ++k)
            for (const auto& a : args) create(as, 6 + k, {a[0], a[1], a[2]}, fmt("[%s %u %u %u]", names[k], a[0], a[1], a[2]));
        out.push_back(fmt("[CreatePcm NULL out] -> %08x", vcall(as, 9, {1, 1, 1, 0})));
        (void)rel(as);
        const GuestAddr as2 = statics("AudioEncodingProperties", "IAudioEncodingPropertiesStatics2");
        for (u32 k = 0; k < 2; ++k)
            for (const auto& a : args)
                create(as2, 6 + k, {a[0], a[1], a[2]}, fmt("[%s %u %u %u]", k ? "CreateFlac" : "CreateAlac", a[0], a[1], a[2]));
        (void)rel(as2);
    }
    {
        const GuestAddr is = statics("ImageEncodingProperties", "IImageEncodingPropertiesStatics");
        create(is, 6, {}, "[CreateJpeg]");
        create(is, 7, {}, "[CreatePng]");
        create(is, 8, {}, "[CreateJpegXR]");
        out.push_back(fmt("[CreateJpeg NULL out] -> %08x", vcall(is, 6, {0})));
        (void)rel(is);
        const GuestAddr is2 = statics("ImageEncodingProperties", "IImageEncodingPropertiesStatics2");
        for (int f : {0, 1, 2, 3, 99, -1}) create(is2, 6, {static_cast<u32>(f)}, fmt("[CreateUncompressed image %d]", f));
        create(is2, 7, {}, "[CreateBmp]");
        (void)rel(is2);
        const GuestAddr is3 = statics("ImageEncodingProperties", "IImageEncodingPropertiesStatics3");
        create(is3, 6, {}, "[CreateHeif]");
        (void)rel(is3);
    }
    {
        const GuestAddr ts = statics("TimedMetadataEncodingProperties", "ITimedMetadataEncodingPropertiesStatics");
        const GuestAddr ud = put_bytes({1, 2, 3, 4, 5});
        create(ts, 6, {}, "[CreatePgs]");
        create(ts, 7, {}, "[CreateSrt]");
        create(ts, 8, {5, ud}, "[CreateSsa 5]");
        create(ts, 8, {0, 0}, "[CreateSsa 0 NULL]");
        create(ts, 8, {0, ud}, "[CreateSsa 0 data]");
        {
            const GuestAddr o = out_ptr();
            out.push_back(fmt("[CreateSsa 5 NULL] -> %08x", vcall(ts, 8, {5, 0, o})));
        }
        create(ts, 9, {5, ud}, "[CreateVobSub 5]");
        create(ts, 9, {0, 0}, "[CreateVobSub 0 NULL]");
        out.push_back(fmt("[CreatePgs NULL out] -> %08x", vcall(ts, 6, {0})));
        (void)rel(ts);
    }
    {
        const std::pair<const char*, u32> p[] = {{"H264ProfileIds", 15}, {"HevcProfileIds", 27}, {"Mpeg2ProfileIds", 10},
                                                 {"Vp9ProfileIds", 8}, {"Av1ProfileIds", 17}};
        for (const auto& [c, last] : p) {
            const GuestAddr f = statics(c, ("I" + std::string(c) + "Statics").c_str());
            std::string l = fmt("[profiles %s]", c);
            for (u32 slot = 6; slot <= last; ++slot) {
                auto [h, v] = get_u32(f, slot, 0x7777);
                l += fmt(" %u:%08x:%d", slot, h, static_cast<i32>(v));
            }
            out.push_back(l);
            (void)rel(f);
        }
    }
    {
        const GuestAddr t = make_type(kVideo, fourcc(0x34363248));
        auto item = [&](const MfGuid& k, u16 vt) {
            MfAttributeStore::Item it;
            it.key = k;
            it.vt = vt;
            return it;
        };
        MfAttributeStore::Item i = item(kAvgBitrate, 19);  // VT_UI4
        i.u32v = 5;
        set_item(t, i);
        i = item(kFrameSize, 21);  // VT_UI8
        i.u64v = (u64{640} << 32) | 480;
        set_item(t, i);
        set_double(t, cg(1), 2.5);
        set_string(t, cg(2), u"text");
        i = item(cg(3), 0x1011);  // VT_VECTOR | VT_UI1
        i.blob = {9, 8, 7};
        set_item(t, i);
        attrs(t)->set_guid(marshaler, cg(4), cg(5));
        const GuestAddr u = p2t(t, iid("IUnknown"));
        const GuestAddr map = props_map(u);
        const std::pair<const char*, MfGuid> keys[] = {{"u32", kAvgBitrate}, {"u64", kFrameSize}, {"double", cg(1)},
                                                       {"string", cg(2)}, {"blob", cg(3)}, {"guid", cg(4)}};
        for (const auto& [n, k] : keys) {
            auto [lh, v] = map_lookup(map, k);
            const GuestAddr pv = qi_ptr(v, pv_iid());
            auto num = pv ? get_u8(pv, 7, 9) : std::pair<u32, u8>{0x80004002u, 9};
            const u32 ty = pv ? get_u32(pv, 6, 0xffffffffu).second : 0xffffffffu;
            out.push_back(fmt("isnum %s lookup %08x type %d IsNumericScalar %08x %d", n, lh, static_cast<int>(ty), num.first,
                              num.second));
            (void)rel(pv);
            (void)rel(v);
        }
        for (GuestAddr q : {map, u, t}) (void)rel(q);
    }
    // MediaEncodingProfile: combase's refusal, checked here instead of the recorded rows.
    for (const auto& l : out)
        if (l.find("[factory MediaEncodingProfile] RoGetActivationFactory") == 0)
            EXPECT_NE(l.find("-> 80040154 null"), std::string::npos) << l;
    std::erase_if(out, [](const std::string& l) { return l.find("MediaEncodingProfile]") != std::string::npos; });
    expect_rows("mf_m7_winrt_sixth_probe", "M7 winrt sixth", [](const std::string& l) {
        return l == "32" || l == "64" || l.rfind("iid ", 0) == 0 || l.find("MediaEncodingProfile]") != std::string::npos;
    });
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

// The kill switch: without the M7 route (VITREO_WS8=0) combase refuses
// these classes as with the gate off.
TEST_P(MfM7MediaPropertiesCombase, KillSwitchLeavesTheClassesUnregistered) {
    combase.set_external_factory({});
    u32 hr = 0;
    EXPECT_EQ(factory("Windows.Media.MediaProperties.VideoEncodingProperties",
                      MfObjectTable::iid(MfIface::ActivationFactory), &hr), 0u);
    EXPECT_EQ(hr, 0x80040154u);  // REGDB_E_CLASSNOTREG
}

// mf_m7_winrt_seventh_probe: the audio static factory methods over a grid of
// (sample rate, channels, bitrate or bits per sample).
TEST_P(MfM7MediaPropertiesCombase, AudioStaticsGridReplay) {
    const GuestAddr as = factory("Windows.Media.MediaProperties.AudioEncodingProperties",
                                 MfObjectTable::iid(MfIface::AudioEncodingPropertiesStatics));
    const GuestAddr as2 = factory("Windows.Media.MediaProperties.AudioEncodingProperties",
                                  MfObjectTable::iid(MfIface::AudioEncodingPropertiesStatics2));
    ASSERT_NE(as, 0u);
    ASSERT_NE(as2, 0u);
    const u32 rates[] = {0, 1000, 7350, 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000, 64000, 88200,
                         96000, 192000, 0xffffffffu};
    const u32 bitrates[] = {0, 8, 7, 96000, 128000, 320000, 1000001, 0xffffffffu};
    const u32 bits[] = {0, 1, 7, 8, 12, 16, 20, 24, 32, 33, 64, 0xffffffffu};
    const char* names[] = {"Aac", "AacAdts", "Mp3", "Wma", "Pcm", "Alac", "Flac"};
    // Slot of each method on its statics interface.
    const std::pair<int, u32> slots[] = {{0, 6}, {0, 7}, {0, 8}, {0, 10}, {0, 9}, {1, 6}, {1, 7}};
    for (int mth = 0; mth < 7; ++mth) {
        const bool uses_bits = mth >= 4;
        const u32* third = uses_bits ? bits : bitrates;
        const usize nthird = uses_bits ? std::size(bits) : std::size(bitrates);
        for (u32 r : rates)
            for (u32 c : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 0xffffffffu})
                for (usize i = 0; i < nthird; ++i) {
                    const GuestAddr mark = data_next;
                    const GuestAddr o = alloc(8);
                    (void)marshaler.write_ptr(o, 0);
                    const GuestAddr f = slots[mth].first ? as2 : as;
                    const u32 hr = vcall(f, slots[mth].second, {r, c, third[i], o});
                    std::string l = fmt("%s %u %u %u -> %08x", names[mth], r, c, third[i], hr);
                    const GuestAddr x = static_cast<GuestAddr>(rd_ptr(o));
                    if (x) {
                        l += compact_items(x);
                        (void)rel(x);
                    }
                    out.push_back(l);
                    data_next = mark;
                }
    }
    (void)rel(as2);
    (void)rel(as);
    expect_rows("mf_m7_winrt_seventh_probe", "M7 winrt seventh", [](const std::string& l) { return l == "32" || l == "64"; });
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

// mf_m7_winrt_eighth_probe: CreateMp3's nBlockSize over every bitrate.
TEST_P(MfM7MediaPropertiesCombase, Mp3BlockSizeReplay) {
    const GuestAddr as = factory("Windows.Media.MediaProperties.AudioEncodingProperties",
                                 MfObjectTable::iid(MfIface::AudioEncodingPropertiesStatics));
    ASSERT_NE(as, 0u);
    for (u32 r : {0u, 1u, 8000u, 11025u, 16000u, 22050u, 24000u, 31999u, 32000u, 44100u, 48000u, 96000u}) {
        std::string l = fmt("mp3 %u:", r);
        for (u32 k = 0; k <= 640; ++k) {
            for (u32 b : {k * 1000u - 1u, k * 1000u, k * 1000u + 1u}) {
                if (k == 0 && b == 0xffffffffu) continue;
                const GuestAddr mark = data_next;
                const GuestAddr o = alloc(8);
                (void)marshaler.write_ptr(o, 0);
                const u32 hr = vcall(as, 8, {r, 2, b, o});
                const GuestAddr x = static_cast<GuestAddr>(rd_ptr(o));
                u32 bs = 0xFFFFFFFFu;
                if (x) {
                    const GuestAddr ud = qi_ptr(x, MfObjectTable::iid(MfIface::AudioEncodingPropertiesWithFormatUserData));
                    const GuestAddr n = alloc(8), d = alloc(8);
                    (void)vcall(ud, 7, {n, d});
                    const GuestAddr data = static_cast<GuestAddr>(rd_ptr(d));
                    if (rd32(n) >= 8) bs = memory.read_u8(data + 6).value() | (memory.read_u8(data + 7).value() << 8);
                    rt().task_free(data);
                    (void)rel(ud);
                    (void)rel(x);
                }
                if (bs != 1 || hr) l += fmt(" %u=%x/%u", b, hr, bs);
                data_next = mark;
            }
        }
        out.push_back(l);
    }
    (void)rel(as);
    expect_rows("mf_m7_winrt_eighth_probe", "M7 winrt eighth", [](const std::string& l) { return l == "32" || l == "64"; });
}

// mf_m7_winrt_ninth_probe: CreateUncompressed over every MediaEncodingSubtypes
// name (read through the subtypes statics) and five sizes.
TEST_P(MfM7MediaPropertiesCombase, UncompressedVideoReplay) {
    const GuestAddr vs = factory("Windows.Media.MediaProperties.VideoEncodingProperties",
                                 MfObjectTable::iid(MfIface::VideoEncodingPropertiesStatics));
    ASSERT_NE(vs, 0u);
    const std::pair<MfIface, u32> st[] = {
        {MfIface::MediaEncodingSubtypesStatics, 45}, {MfIface::MediaEncodingSubtypesStatics2, 9},
        {MfIface::MediaEncodingSubtypesStatics3, 7}, {MfIface::MediaEncodingSubtypesStatics4, 6},
        {MfIface::MediaEncodingSubtypesStatics5, 6}, {MfIface::MediaEncodingSubtypesStatics6, 9},
        {MfIface::MediaEncodingSubtypesStatics7, 6}};
    const u32 sizes[][2] = {{0, 0}, {640, 480}, {640, 0}, {0, 480}, {0xffffffffu, 1}};
    for (const auto& [iface, last] : st) {
        const GuestAddr f = factory("Windows.Media.MediaProperties.MediaEncodingSubtypes", MfObjectTable::iid(iface));
        ASSERT_NE(f, 0u);
        for (u32 slot = 6; slot <= last; ++slot) {
            auto [nh, name] = get_ptr(f, slot);
            EXPECT_EQ(nh, 0u);
            for (const auto& sz : sizes) {
                const GuestAddr mark = data_next;
                const GuestAddr o = alloc(8);
                (void)marshaler.write_ptr(o, 0);
                const u32 hr = vcall(vs, 8, {name, sz[0], sz[1], o});
                std::string l = fmt("uncompressed \"%s\" %u %u -> %08x", hs(name).c_str(), sz[0], sz[1], hr);
                const GuestAddr x = static_cast<GuestAddr>(rd_ptr(o));
                if (x) {
                    l += compact_items(x);
                    (void)rel(x);
                }
                out.push_back(l);
                data_next = mark;
            }
            rt().services.delete_hstring(marshaler, name);
        }
        (void)rel(f);
    }
    (void)rel(vs);
    expect_rows("mf_m7_winrt_ninth_probe", "M7 winrt ninth", [](const std::string& l) { return l == "32" || l == "64"; });
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

// mf_m7_winrt_tenth_probe: the undocumented {d3fe4147-...} that the video
// object's GetIids lists. Windows answers its QueryInterface (S_OK, same
// identity, a vtable distinct from every documented interface's, no
// IUnknown / IInspectable slot shared, no slot-count bound recoverable from
// the vtable: the 64-slot scan cap is reached). No SDK header or metadata
// declares it (searched winoracle's Include, UnionMetadata and
// System32\WinMetadata), so its methods cannot be built from a contract.
// Not documented: Vitreo refuses the QI
// (E_NOINTERFACE, NULL out). This test pins both sides: the recording still
// says Windows answers, and Vitreo still refuses; the audio object's refusal
// matches Windows exactly.
TEST_P(MfM7MediaPropertiesCombase, UndocumentedVideoInterfaceIsADocumentationGap) {
    const MfGuid d3fe = mf_guid(0xd3fe4147, 0x978a, 0x4943, 0xa6, 0xc0, 0x80, 0x02, 0x18, 0x42, 0xea, 0xcd);
    const auto rec = Recording::load("mf_m7_winrt_tenth_probe", is64 ? 64 : 32).section("M7 winrt tenth");
    auto recorded = [&](const std::string& prefix) {
        for (const auto& l : rec)
            if (l.rfind(prefix, 0) == 0) return l;
        return std::string("<none>");
    };
    auto qi_row = [&](const std::string& tag, GuestAddr o) {
        ASSERT_NE(o, 0u) << tag;
        u32 hr = 0;
        const GuestAddr p = qi_ptr(o, d3fe, &hr);
        out.push_back(fmt("%s qi d3fe %08x %s", tag.c_str(), hr, p ? "ptr" : "null"));
        (void)rel(p);
    };
    const GuestAddr v = activate("video");
    qi_row("activated video", v);
    (void)rel(v);
    const GuestAddr t = make_type(kVideo, fourcc(0x3231564e));  // NV12
    u32 h = 0;
    const GuestAddr u = p2t(t, iid("IInspectable"), &h);
    EXPECT_EQ(h, 0u);
    qi_row("p2t NV12", u);
    (void)rel(u);
    (void)rel(t);
    const GuestAddr a = activate("audio");
    qi_row("activated audio", a);
    (void)rel(a);
    ASSERT_EQ(out.size(), 3u);
    // Windows' side of the gap, as recorded.
    EXPECT_EQ(recorded("activated video qi d3fe"), "activated video qi d3fe 00000000 ptr");
    EXPECT_EQ(recorded("p2t NV12 qi d3fe"), "p2t NV12 qi d3fe 00000000 ptr");
    EXPECT_EQ(recorded("activated video identity same"), "activated video identity same 1");
    EXPECT_EQ(recorded("activated video leading code slots"), "activated video leading code slots 64");
    for (const auto& l : rec)
        if (l.find(" same_vtable ") != std::string::npos)
            EXPECT_NE(l.find("same_ptr 0 same_vtable 0 shared_slots0_5 00"), std::string::npos) << l;
    // Vitreo's side: the documented refusal.
    EXPECT_EQ(out[0], "activated video qi d3fe 80004002 null");
    EXPECT_EQ(out[1], "p2t NV12 qi d3fe 80004002 null");
    // Where Windows refuses, Vitreo matches it.
    EXPECT_EQ(out[2], recorded("activated audio qi d3fe"));
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
}

INSTANTIATE_TEST_SUITE_P(Bitness, MfM7MediaPropertiesCombase, ::testing::Values(false, true),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

}  // namespace
