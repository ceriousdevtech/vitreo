// SPDX-License-Identifier: LGPL-2.1-only
//
// The factory inventory. Every mfplat.dll export that had neither a staged
// nor a live handler is classified here; the built ones replay
// tests/oracle_data/mf_m7_probe{64,32}.expected "== M7 factory inventory"
// line by line through the gate-on table production registers.
#include "mf_m7_live_fixture.hpp"

#include "mf_oracle_replay.hpp"

#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_inventory_exports.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "vitreo/com_iids.hpp"
#include "vitreo/graphics_iids.hpp"
#include "winapi/media/media_iids.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

constexpr u32 kMfVersion = 0x20070;

std::string rowf(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}
constexpr u32 E_NOTIMPL_V = 0x80004001u;

enum class Disposition {
    Built,           ///< works as on Windows (replayed below)
    WindowsFailure,  ///< fails as Windows does on a machine without the feature (replayed below)
    NoSdkPrototype,  ///< no 26100 SDK declaration: the table refusal stays (M2 rule)
    Owed,            ///< recorded, not yet built: still the table refusal
    Partial,         ///< the recorded rows are served; the rest is refused loudly (owed)
};
struct Row {
    const char* name;
    Disposition d;
    const char* reason;
};

// mfplat.dll. Owed rows name what the recording holds for them.
const Row kInventory[] = {
    {"MFConvertToFP16Array", Disposition::Built, "recorded half-float rule"},
    {"MFConvertFromFP16Array", Disposition::Built, "recorded half-float rule"},
    {"MFConvertColorInfoToDXVA", Disposition::Built, "DXVA2_ExtendedFormat packing, SampleFormat kept"},
    {"MFConvertColorInfoFromDXVA", Disposition::Built, "fields at or above _Last become 0"},
    {"MFCreateContentProtectionDevice", Disposition::WindowsFailure, "E_NOINTERFACE, out NULL"},
    {"MFIsContentProtectionDeviceSupported", Disposition::WindowsFailure, "S_OK, FALSE"},
    {"MFGetContentProtectionSystemCLSID", Disposition::WindowsFailure, "MF_E_NOT_FOUND"},
    {"MFCreateContentDecryptorContext", Disposition::WindowsFailure, "E_INVALIDARG without a device"},
    {"MFCreateVideoDecryptorContext", Disposition::NoSdkPrototype, "not in mfapi.h / mfidl.h 26100"},
    {"MFStreamDescriptorProtectMediaType", Disposition::NoSdkPrototype, "not in mfapi.h / mfidl.h 26100"},
    {"MFCreateSharedMemoryMediaBufferFromMediaType", Disposition::NoSdkPrototype, "not in mfapi.h / mfidl.h 26100"},
    {"MFTraceError", Disposition::NoSdkPrototype, "not in mfapi.h / mfidl.h 26100"},
    {"MFTraceFuncEnter", Disposition::NoSdkPrototype, "not in mfapi.h / mfidl.h 26100"},
    {"MFCreateD3D12SynchronizationObject", Disposition::Partial, "mfd3d12.h; NULL device E_INVALIDARG; a device refused (no D3D12 here)"},
    {"CreatePropertyStore", Disposition::Built, "count, SetValue, QI rows"},
    {"MFCombineSamples", Disposition::Built, "merge rows, cap, untimed base"},
    {"MFSplitSample", Disposition::Built, "split rows, 8007007a when the array is short"},
    {"MFCreateDXGICrossAdapterBuffer", Disposition::Partial, "D3D11 / non-texture rows; a D3D12 resource refused (no D3D12 here)"},
    {"MFCreateDXSurfaceBuffer", Disposition::Built, "surface buffer rows (mf_m7_inventory_b/c_probe); a format without a layout refused loudly"},
    {"MFCreateMediaExtensionActivate", Disposition::Built, "activate rows, IPersistStream (mf_m7_inventory_b_probe)"},
    {"MFCreateMediaTypeFromProperties", Disposition::Built, "QI rows; media-properties objects and maps (test_mf_m7_media_properties)"},
    {"MFCreatePropertiesFromMediaType", Disposition::Built, "Windows.Media.MediaProperties objects (test_mf_m7_media_properties)"},
    {"MFCreateMediaTypeFromRepresentation", Disposition::Built, "AM_MEDIA_TYPE rows, c00d36b7, 80070057"},
    {"MFCreateMuxStreamAttributes", Disposition::Built, "mf_m7_inventory_b_probe mux rows"},
    {"MFCreateMuxStreamMediaType", Disposition::Built, "mf_m7_inventory_b_probe mux rows"},
    {"MFCreateMuxStreamSample", Disposition::Built, "mf_m7_inventory_b_probe mux rows"},
    {"MFCreateVideoMediaTypeFromBitMapInfoHeader", Disposition::WindowsFailure, "E_FAIL for every input"},
    {"MFCreateVideoMediaTypeFromBitMapInfoHeaderEx", Disposition::Built, "type rows"},
    {"MFCreateVideoMediaTypeFromVideoInfoHeader", Disposition::Built, "MFInitMediaTypeFromVideoInfoHeader plus PAR / interlace"},
    {"MFCreateVideoMediaTypeFromVideoInfoHeader2", Disposition::Built, "MFInitMediaTypeFromVideoInfoHeader2 into a new type"},
    {"MFCreateWICBitmapBuffer", Disposition::Built, "bitmap buffer rows (mf_m7_inventory_b/c_probe)"},
    {"MFSerializeAttributesToStream", Disposition::Built, "stream bytes; BYREF IUnknown items refused (no CoMarshalInterface)"},
    {"MFDeserializeAttributesFromStream", Disposition::Built, "round-trip rows; BYREF interfaces refused"},
    {"MFUnwrapMediaType", Disposition::Built, "MF_MT_WRAPPED_TYPE blob, c00d36e6 when absent"},
    {"MFWrapMediaType", Disposition::Built, "major, wrapped blob, subtype"},
    {"MFValidateMediaTypeSize", Disposition::Built, "size and content rows"},
};

class MfM7Inventory : public MfM7LiveFixture {
protected:
    std::vector<std::string> section() {
        return Recording::load("mf_m7_probe", is64 ? 64 : 32).section("M7 factory inventory");
    }
    std::string recorded(const std::string& prefix) {
        for (const auto& l : section())
            if (l.rfind(prefix, 0) == 0) return l;
        ADD_FAILURE() << "no recorded row " << prefix;
        return {};
    }
    void put32(GuestAddr at, u32 v) { ASSERT_TRUE(memory.write_u32(at, v).is_ok()); }
};

// Every F5 name is in the recording's export list and classified; Built and
// WindowsFailure rows no longer answer the table refusal; the others still do.
TEST_P(MfM7Inventory, EveryTableRefusalIsClassified) {
    load_modules(true);
    std::set<std::string> exported;
    for (const auto& l : section())
        if (l.rfind("export ", 0) == 0) exported.insert(l.substr(7, l.find(':') - 7));
    std::set<std::string> classified;
    for (const Row& r : kInventory) {
        SCOPED_TRACE(r.name);
        EXPECT_TRUE(classified.insert(r.name).second);
        EXPECT_EQ(exported.count(r.name), 1u);
        ASSERT_TRUE(has("mfplat.dll", r.name));
        // All-zero arguments (NULL pointers, count 0): a refusal answers
        // E_NOTIMPL before reading any of them.
        const u32 hr = call32("mfplat.dll", r.name, std::vector<u64>(12, 0));
        clear_pending();
        const bool refusal = hr == E_NOTIMPL_V;
        const bool served = r.d == Disposition::Built || r.d == Disposition::WindowsFailure || r.d == Disposition::Partial;
        EXPECT_EQ(refusal, !served) << std::hex << hr;
    }
    EXPECT_EQ(classified, exported);
}

TEST_P(MfM7Inventory, D3D12SyncRowsReplay) {
    load_modules(true);
    const GuestAddr o = out_ptr();
    const u32 h = call32("mfplat.dll", "MFCreateD3D12SynchronizationObject", {0, put_guid(MfGuid{}), o});
    EXPECT_EQ(rowf("MFCreateD3D12SynchronizationObject(NULL device) -> %08x", h),
              recorded("MFCreateD3D12SynchronizationObject(NULL device) -> "));
    EXPECT_EQ(rowf("MFCreateD3D12SynchronizationObject(NULL device) out=%s", untouched_ptr(o) ? "unchanged" : (rd_ptr(o) ? "set" : "null")),
              recorded("MFCreateD3D12SynchronizationObject(NULL device) out="));
}

TEST_P(MfM7Inventory, HalfFloatRowsReplay) {
    load_modules(true);
    ASSERT_EQ(call32("mfplat.dll", "MFStartup", {kMfVersion, 0}), 0u);
    const float in[7] = {0.0f, 1.0f, -2.0f, 65504.0f, 1e-8f, 70000.0f, 0.333333f};
    const GuestAddr src = alloc(28), half = alloc(14), back = alloc(28);
    for (u32 i = 0; i < 7; ++i) {
        u32 bits;
        std::memcpy(&bits, &in[i], 4);
        put32(src + i * 4, bits);
    }
    fill(half, 14, 0xCC);
    std::string got = rowf("MFConvertToFP16Array -> %08x", call32("mfplat.dll", "MFConvertToFP16Array", {half, src, 7}));
    for (u32 i = 0; i < 7; ++i) got += rowf(" %04x", memory.read_u16(half + i * 2).value_or(0));
    EXPECT_EQ(got, recorded("MFConvertToFP16Array -> "));
    got = rowf("MFConvertFromFP16Array -> %08x", call32("mfplat.dll", "MFConvertFromFP16Array", {back, half, 7}));
    for (u32 i = 0; i < 7; ++i) got += rowf(" %08x", rd32(back + i * 4));
    EXPECT_EQ(got, recorded("MFConvertFromFP16Array -> "));
    EXPECT_EQ(rowf("MFConvertToFP16Array(count 0) -> %08x", call32("mfplat.dll", "MFConvertToFP16Array", {half, src, 0})),
              recorded("MFConvertToFP16Array(count 0) -> "));
    // The rule's other branches (Learn gives none; the same algorithm the
    // rows pin): sign of a flushed value, a half denormal, saturation.
    EXPECT_EQ(mf_float_to_half(0x80000000u), 0x8000u);
    EXPECT_EQ(mf_float_to_half(0x33800000u), 0x0001u);  // 2^-24, the smallest half denormal
    EXPECT_EQ(mf_half_to_float(0x0001u), 0x33800000u);
    EXPECT_EQ(mf_float_to_half(0x48000000u), 0x7FFFu);  // 131072 > 131008
    EXPECT_EQ(mf_half_to_float(0x7FFFu), 0x47FFE000u);  // 131008
    EXPECT_EQ(call32("mfplat.dll", "MFShutdown", {}), 0u);
}

TEST_P(MfM7Inventory, DxvaColorInfoRowsReplay) {
    load_modules(true);
    // An MFVIDEOFORMAT carrying the probe's BT.709 colour fields at their
    // mfobjects.h offsets (chroma 24, transfer 32, primaries 36, matrix 40,
    // lighting 44, range 56): siting MPEG2 5, transfer 709 5, primaries
    // BT709 2, matrix BT709 1, lighting dim 3, range 16_235 2.
    const GuestAddr vf = alloc(256);
    fill(vf, 256, 0);
    put32(vf, 256);
    put32(vf + 24, 5);
    put32(vf + 32, 5);
    put32(vf + 36, 2);
    put32(vf + 40, 1);
    put32(vf + 44, 3);
    put32(vf + 56, 2);
    const GuestAddr dx = alloc(4);
    put32(dx, 0xCCCCCCCCu);
    const u32 h = call32("mfplat.dll", "MFConvertColorInfoToDXVA", {dx, vf});
    EXPECT_EQ(rowf("MFConvertColorInfoToDXVA(BT.709 type) -> %08x 0x%08x", h, rd32(dx)),
              recorded("MFConvertColorInfoToDXVA(BT.709 type) -> "));
    auto fields = [&](const char* tag, u32 hr) {
        return rowf("MFConvertColorInfoFromDXVA(%s) -> %08x matrix=%u primaries=%u transfer=%u range=%u siting=%u lighting=%u",
                    tag, hr, rd32(vf + 40), rd32(vf + 36), rd32(vf + 32), rd32(vf + 56), rd32(vf + 24), rd32(vf + 44));
    };
    put32(vf + 36, 0);
    EXPECT_EQ(fields("0", call32("mfplat.dll", "MFConvertColorInfoFromDXVA", {vf, 0})),
              recorded("MFConvertColorInfoFromDXVA(0) -> "));
    EXPECT_EQ(fields("round trip", call32("mfplat.dll", "MFConvertColorInfoFromDXVA", {vf, rd32(dx)})),
              recorded("MFConvertColorInfoFromDXVA(round trip) -> "));
    EXPECT_EQ(fields("0xFFFFFFFF", call32("mfplat.dll", "MFConvertColorInfoFromDXVA", {vf, 0xFFFFFFFFu})),
              recorded("MFConvertColorInfoFromDXVA(0xFFFFFFFF) -> "));
}

TEST_P(MfM7Inventory, ContentProtectionRowsReplay) {
    load_modules(true);
    static constexpr MfGuid kPlayReady = mf_guid(0xf4637010, 0x03c3, 0x42cd, 0xb9, 0x32, 0xb4, 0x8a, 0xdf, 0x3a, 0x6a, 0x54);
    struct Sys { const char* n; GuestAddr g; };
    const Sys systems[] = {{"PlayReady", put_guid(kPlayReady)}, {"GUID_NULL", put_guid(MfGuid{})}};
    auto out_state = [&](GuestAddr p) { return untouched_ptr(p) ? "unchanged" : (rd_ptr(p) ? "set" : "null"); };
    for (const Sys& s : systems) {
        const GuestAddr p = out_ptr();
        const u32 hr = call32("mfplat.dll", "MFCreateContentProtectionDevice", {s.g, p});
        EXPECT_EQ(rowf("MFCreateContentProtectionDevice(%s) -> %08x out=%s", s.n, hr, out_state(p)),
                  recorded(rowf("MFCreateContentProtectionDevice(%s) -> ", s.n)));
        const GuestAddr b = alloc(4);
        put32(b, 7);
        const u32 hs = call32("mfplat.dll", "MFIsContentProtectionDeviceSupported", {s.g, b});
        EXPECT_EQ(rowf("MFIsContentProtectionDeviceSupported(%s) -> %08x supported=%d", s.n, hs, static_cast<int>(rd32(b))),
                  recorded(rowf("MFIsContentProtectionDeviceSupported(%s) -> ", s.n)));
        const GuestAddr c = put_guid(MfGuid{});
        const u32 hc = call32("mfplat.dll", "MFGetContentProtectionSystemCLSID", {s.g, c});
        MfGuid cl{};
        ASSERT_TRUE(marshaler.read_struct<MfGuid>(c).is_ok());
        cl = marshaler.read_struct<MfGuid>(c).value();
        EXPECT_EQ(rowf("MFGetContentProtectionSystemCLSID(%s) -> %08x clsid=%s", s.n, hc, cl == MfGuid{} ? "null" : "set"),
                  recorded(rowf("MFGetContentProtectionSystemCLSID(%s) -> ", s.n)));
        const GuestAddr pc = out_ptr();
        EXPECT_EQ(rowf("MFCreateContentDecryptorContext(%s, NULL, NULL) -> %08x", s.n,
                       call32("mfplat.dll", "MFCreateContentDecryptorContext", {s.g, 0, 0, pc})),
                  recorded(rowf("MFCreateContentDecryptorContext(%s, NULL, NULL) -> ", s.n)));
    }
    const GuestAddr pr = systems[0].g;
    EXPECT_EQ(rowf("MFCreateContentProtectionDevice(PlayReady, NULL) -> %08x",
                   call32("mfplat.dll", "MFCreateContentProtectionDevice", {pr, 0})),
              recorded("MFCreateContentProtectionDevice(PlayReady, NULL) -> "));
    EXPECT_EQ(rowf("MFIsContentProtectionDeviceSupported(PlayReady, NULL) -> %08x",
                   call32("mfplat.dll", "MFIsContentProtectionDeviceSupported", {pr, 0})),
              recorded("MFIsContentProtectionDeviceSupported(PlayReady, NULL) -> "));
    EXPECT_EQ(rowf("MFGetContentProtectionSystemCLSID(PlayReady, NULL) -> %08x",
                   call32("mfplat.dll", "MFGetContentProtectionSystemCLSID", {pr, 0})),
              recorded("MFGetContentProtectionSystemCLSID(PlayReady, NULL) -> "));
}

/// The probe's m7_type_rows: "<tag> -> hr set|null", then for a type
/// "<tag> count -> 00000000 N" and one "<tag> KEY -> 00000000 value" per
/// attribute (compared as a set: Windows' enumeration order is its own).
std::string key_name(const MfGuid& k) {
    using namespace mfguid;
    const std::pair<MfGuid, const char*> names[] = {
        {MF_MT_FRAME_SIZE, "MF_MT_FRAME_SIZE"}, {MF_MT_AVG_BITRATE, "MF_MT_AVG_BITRATE"},
        {MF_MT_MAJOR_TYPE, "MF_MT_MAJOR_TYPE"}, {MF_MT_DEFAULT_STRIDE, "MF_MT_DEFAULT_STRIDE"},
        {MF_MT_FIXED_SIZE_SAMPLES, "MF_MT_FIXED_SIZE_SAMPLES"}, {MF_MT_FRAME_RATE, "MF_MT_FRAME_RATE"},
        {MF_MT_PIXEL_ASPECT_RATIO, "MF_MT_PIXEL_ASPECT_RATIO"},
        {MF_MT_ALL_SAMPLES_INDEPENDENT, "MF_MT_ALL_SAMPLES_INDEPENDENT"}, {MF_MT_SAMPLE_SIZE, "MF_MT_SAMPLE_SIZE"},
        {MF_MT_INTERLACE_MODE, "MF_MT_INTERLACE_MODE"}, {MF_MT_SUBTYPE, "MF_MT_SUBTYPE"},
        {MF_MT_PAN_SCAN_ENABLED, "MF_MT_PAN_SCAN_ENABLED"}, {MF_MT_PAN_SCAN_APERTURE, "MF_MT_PAN_SCAN_APERTURE"},
        {MF_MT_MINIMUM_DISPLAY_APERTURE, "MF_MT_MINIMUM_DISPLAY_APERTURE"},
        {MF_MT_PAD_CONTROL_FLAGS, "MF_MT_PAD_CONTROL_FLAGS"}, {MF_MT_SOURCE_CONTENT_HINT, "MF_MT_SOURCE_CONTENT_HINT"},
        {MF_MT_DRM_FLAGS, "MF_MT_DRM_FLAGS"}, {MF_MT_PALETTE, "MF_MT_PALETTE"},
        // mfapi.h MF_MT_WRAPPED_TYPE.
        {mf_guid(0x4d3f7b23, 0xd02f, 0x4e6c, 0x9b, 0xee, 0xe4, 0xbf, 0x2c, 0x6c, 0x69, 0x5d), "MF_MT_WRAPPED_TYPE"},
    };
    for (const auto& [g, n] : names)
        if (g == k) return n;
    u8 b[16];
    std::memcpy(b, &k, 16);
    u32 d1;
    u16 d2, d3;
    std::memcpy(&d1, b, 4);
    std::memcpy(&d2, b + 4, 2);
    std::memcpy(&d3, b + 6, 2);
    return rowf("{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", d1, d2, d3, b[8], b[9], b[10], b[11], b[12], b[13],
                b[14], b[15]);
}
std::string guid_value(const MfGuid& g) {
    if (g == mfguid::MFMediaType_Video) return "MFMediaType_Video";
    if (g == mft::MFVideoFormat_NV12) return "MFVideoFormat_NV12";
    if (g == mft::MFVideoFormat_RGB32) return "MFVideoFormat_RGB32";
    if (g == mft::MFVideoFormat_RGB8) return "MFVideoFormat_RGB8";
    // mfapi.h MFMediaType_Protected.
    if (g == mf_guid(0x7b4b6fe6, 0x9d04, 0x4494, 0xbe, 0x14, 0x7e, 0x0b, 0xd0, 0x76, 0xc8, 0xe4))
        return "MFMediaType_Protected";
    return "unnamed";
}

class MfM7InventoryTypes : public MfM7Inventory {
protected:
    std::multiset<std::string> type_rows(const std::string& tag, u32 hr, GuestAddr out) {
        std::multiset<std::string> rows;
        const GuestAddr t = hr == 0 ? static_cast<GuestAddr>(rd_ptr(out)) : 0;
        rows.insert(rowf("%s -> %08x %s", tag.c_str(), hr, t ? "set" : "null"));
        if (!t) return rows;
        auto obj = mgr.table().find_as<MfMediaTypeObject>(t);
        EXPECT_TRUE(obj);
        if (!obj) return rows;
        const auto items = obj->attrs.items();
        rows.insert(rowf("%s count -> 00000000 %zu", tag.c_str(), items.size()));
        for (const auto& it : items) {
            std::string v;
            switch (it.vt) {
                case kVtUi4: v = rowf("u32=%u", it.u32v); break;
                case kVtUi8: v = rowf("u64=%u,%u", static_cast<u32>(it.u64v >> 32), static_cast<u32>(it.u64v)); break;
                case kVtClsid: v = "guid=" + guid_value(it.guid); break;
                case kVtBlob: v = rowf("blob len=%zu", it.blob.size()); break;
                default: v = rowf("vt=%u", it.vt); break;
            }
            rows.insert(rowf("%s %s -> 00000000 %s", tag.c_str(), key_name(it.key).c_str(), v.c_str()));
        }
        (void)mgr.table().release(marshaler, t);
        return rows;
    }
    std::multiset<std::string> recorded_rows(const std::string& tag) {
        std::multiset<std::string> rows;
        for (const auto& l : section()) {
            if (l.rfind(tag + " ", 0) != 0) continue;
            const std::string rest = l.substr(tag.size() + 1);
            // Rows of a longer tag that starts with this one ("... NULL subtype").
            if (rest.rfind("->", 0) != 0 && rest.rfind("count ->", 0) != 0 && rest.rfind("MF_MT_", 0) != 0 &&
                rest.rfind("{", 0) != 0)
                continue;
            rows.insert(l);
        }
        return rows;
    }
    /// KS_VIDEOINFOHEADER2 (ksmedia.h) as the probe fills it: rcSource,
    /// rcTarget, dwBitRate, dwBitErrorRate, AvgTimePerFrame, dwInterlaceFlags,
    /// dwCopyProtectFlags, dwPictAspectRatioX/Y, dwControlFlags, dwReserved2,
    /// then the BITMAPINFOHEADER at 72 (112 bytes).
    GuestAddr vih2(u32 src_right, u32 src_bottom, u32 interlace) {
        const GuestAddr v = alloc(112);
        fill(v, 112, 0);
        put32(v + 8, src_right);
        put32(v + 12, src_bottom);
        put32(v + 32, 1000000);
        EXPECT_TRUE(memory.write_u64(v + 40, 333333).is_ok());
        put32(v + 48, interlace);
        put32(v + 56, 4);
        put32(v + 60, 3);
        bmi(v + 72, 12, 0x3231564E /* 'NV12' */, 176 * 144 * 3 / 2);
        return v;
    }
    void bmi(GuestAddr b, u32 bits, u32 compression, u32 size_image) {
        put32(b, 40);
        put32(b + 4, 176);
        put32(b + 8, 144);
        ASSERT_TRUE(memory.write_u16(b + 12, 1).is_ok());
        ASSERT_TRUE(memory.write_u16(b + 14, static_cast<u16>(bits)).is_ok());
        put32(b + 16, compression);
        put32(b + 20, size_image);
    }
};

TEST_P(MfM7InventoryTypes, VideoInfoHeaderRowsReplay) {
    load_modules(true);
    const GuestAddr nv12 = put_guid(mft::MFVideoFormat_NV12), rgb32 = put_guid(mft::MFVideoFormat_RGB32);
    auto v2call = [&](GuestAddr v, u32 cb, GuestAddr sub, GuestAddr out) {
        return call32("mfplat.dll", "MFCreateVideoMediaTypeFromVideoInfoHeader2", is64 ? std::vector<u64>{v, cb, 0, sub, out}
                                                                                     : std::vector<u64>{v, cb, 0, 0, sub, out});
    };
    struct V2 { std::string tag; u32 r, b, il; bool null_sub; };
    for (const V2& c : {V2{"VideoInfoHeader2 NV12 176x144", 0, 0, 0, false},
                        V2{"VideoInfoHeader2 NV12 176x144 NULL subtype", 0, 0, 0, true},
                        V2{"VideoInfoHeader2 NV12 source rect 160x120 interlace 0x80", 160, 120, 0x80, false}}) {
        SCOPED_TRACE(c.tag);
        const GuestAddr out = out_ptr();
        const u32 hr = v2call(vih2(c.r, c.b, c.il), 112, c.null_sub ? 0 : nv12, out);
        EXPECT_EQ(type_rows(c.tag, hr, out), recorded_rows(c.tag));
    }
    const GuestAddr out = out_ptr();
    EXPECT_EQ(rowf("VideoInfoHeader2 short size -> %08x", v2call(vih2(0, 0, 0), 40, nv12, out)),
              recorded("VideoInfoHeader2 short size -> "));
    (void)v2call(vih2(0, 0, 0), 112, nv12, 0);
    EXPECT_TRUE(pending_av());  // "VideoInfoHeader2 NULL out: exception c0000005"
    clear_pending();

    // KS_VIDEOINFOHEADER: rcSource, rcTarget, dwBitRate, dwBitErrorRate,
    // AvgTimePerFrame, then the BITMAPINFOHEADER at 48 (88 bytes).
    const GuestAddr v1 = alloc(88);
    fill(v1, 88, 0);
    ASSERT_TRUE(memory.write_u64(v1 + 40, 333333).is_ok());
    bmi(v1 + 48, 32, 0 /* BI_RGB */, 176 * 144 * 4);
    for (bool null_sub : {false, true}) {
        const std::string tag = null_sub ? "VideoInfoHeader RGB32 176x144 NULL subtype" : "VideoInfoHeader RGB32 176x144";
        SCOPED_TRACE(tag);
        const GuestAddr o = out_ptr();
        const GuestAddr sub = null_sub ? 0 : rgb32;
        // (vih, 88, 1, 1, MFVideoInterlace_Progressive, 0 flags, subtype, out)
        const u32 hr = call32("mfplat.dll", "MFCreateVideoMediaTypeFromVideoInfoHeader",
                              is64 ? std::vector<u64>{v1, 88, 1, 1, 2, 0, sub, o}
                                   : std::vector<u64>{v1, 88, 1, 1, 2, 0, 0, sub, o});
        EXPECT_EQ(type_rows(tag, hr, o), recorded_rows(tag));
    }
}

TEST_P(MfM7InventoryTypes, WrapRowsReplay) {
    load_modules(true);
    // The probe's type: MFCreateMediaType, Video, NV12, 176x144, 30/1.
    const GuestAddr to = out_ptr();
    ASSERT_EQ(call32("mfplat.dll", "MFCreateMediaType", {to}), 0u);
    const GuestAddr nv12 = static_cast<GuestAddr>(rd_ptr(to));
    {
        auto o = mgr.table().find_as<MfMediaTypeObject>(nv12);
        ASSERT_TRUE(o);
        o->attrs.set_guid(marshaler, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        o->attrs.set_guid(marshaler, mfguid::MF_MT_SUBTYPE, mft::MFVideoFormat_NV12);
        o->attrs.set_u64(marshaler, mfguid::MF_MT_FRAME_SIZE, (u64{176} << 32) | 144);
        o->attrs.set_u64(marshaler, mfguid::MF_MT_FRAME_RATE, (u64{30} << 32) | 1);
    }
    const GuestAddr protected_major =
        put_guid(mf_guid(0x7b4b6fe6, 0x9d04, 0x4494, 0xbe, 0x14, 0x7e, 0x0b, 0xd0, 0x76, 0xc8, 0xe4));
    const GuestAddr sub = put_guid(mf_guid(0x7a1c0702, 0x2222, 0x4b4b, 0x9c, 0x9c, 1, 2, 3, 4, 5, 6));
    const std::string tag = "MFWrapMediaType(NV12, Protected, sub)";
    const GuestAddr wo = out_ptr();
    const u32 hw = call32("mfplat.dll", "MFWrapMediaType", {nv12, protected_major, sub, wo});
    ASSERT_EQ(hw, 0u);
    const GuestAddr wrapped = static_cast<GuestAddr>(rd_ptr(wo));
    ASSERT_EQ(call32("mfplat.dll", "MFUnwrapMediaType", {wrapped, to}), 0u);  // before type_rows releases it
    const GuestAddr unwrapped = static_cast<GuestAddr>(rd_ptr(to));
    EXPECT_EQ(type_rows(tag, hw, wo), recorded_rows(tag));
    EXPECT_EQ(rowf("MFUnwrapMediaType -> %08x %s", 0u, unwrapped ? "set" : "null"), recorded("MFUnwrapMediaType -> "));
    ASSERT_NE(unwrapped, 0u);
    // "unwrapped IsEqual flags=0xf identity=other".
    EXPECT_NE(unwrapped, nv12);
    auto items_of = [&](GuestAddr t) {
        auto v = mgr.table().find_as<MfMediaTypeObject>(t)->attrs.items();
        std::multiset<std::string> keys;
        for (const auto& it : v) keys.insert(key_name(it.key) + rowf(" %u %llx", it.vt, (unsigned long long)it.u64v) +
                                             guid_value(it.guid));
        return keys;
    };
    EXPECT_EQ(items_of(unwrapped), items_of(nv12));
    EXPECT_EQ(recorded("unwrapped IsEqual "), "unwrapped IsEqual flags=0xf identity=other");
    (void)mgr.table().release(marshaler, unwrapped);
    // "MFUnwrapMediaType(not wrapped) -> c00d36e6 null".
    ASSERT_TRUE(marshaler.write_ptr(to, 0x1234).is_ok());
    const u32 hn = call32("mfplat.dll", "MFUnwrapMediaType", {nv12, to});
    EXPECT_EQ(rowf("MFUnwrapMediaType(not wrapped) -> %08x %s", hn, rd_ptr(to) ? "set" : "null"),
              recorded("MFUnwrapMediaType(not wrapped) -> "));
    // "MFWrapMediaType(NULL orig): exception c0000005".
    (void)call32("mfplat.dll", "MFWrapMediaType", {0, protected_major, sub, wo});
    EXPECT_TRUE(pending_av());
    clear_pending();
    EXPECT_EQ(recorded("MFWrapMediaType(NULL orig)"), "MFWrapMediaType(NULL orig): exception c0000005");
    (void)mgr.table().release(marshaler, nv12);
}

// ---- mf_m7_more_probe "== M7 inventory more" ----------

class MfM7InventoryMore : public MfM7InventoryTypes {
protected:
    std::vector<std::string> more() {
        return Recording::load("mf_m7_more_probe", is64 ? 64 : 32).section("M7 inventory more");
    }
    std::string more_row(const std::string& prefix) {
        for (const auto& l : more())
            if (l.rfind(prefix, 0) == 0) return l;
        ADD_FAILURE() << "no recorded row " << prefix;
        return {};
    }
    std::multiset<std::string> more_rows(const std::string& tag) {
        std::multiset<std::string> rows;
        for (const auto& l : more()) {
            if (l.rfind(tag + " ", 0) != 0) continue;
            const std::string rest = l.substr(tag.size() + 1);
            if (rest.rfind("->", 0) != 0 && rest.rfind("count ->", 0) != 0 && rest.rfind("MF_MT_", 0) != 0 &&
                rest.rfind("{", 0) != 0)
                continue;
            rows.insert(l);
        }
        return rows;
    }
    /// A guest IStream over host bytes (CreateStreamOnHGlobal in the probe):
    /// Read, Write, Seek, Stat.
    struct Mem {
        std::vector<u8> data;
        u64 pos{0};
    };
    GuestAddr mem_stream(std::shared_ptr<Mem> mem) {
        const GuestAddr s = make_fake({kIID_IStream});
        FakeGuestObject& f = fake(s);
        f.slots[3] = [mem](Marshaler& m, const u64* a, usize) {
            const u32 n = static_cast<u32>(a[2]);
            const u32 got =
                mem->pos >= mem->data.size() ? 0u : static_cast<u32>(std::min<u64>(n, mem->data.size() - mem->pos));
            if (got) (void)m.memory().write_bytes(static_cast<GuestAddr>(a[1]), mem->data.data() + mem->pos, got);
            mem->pos += got;
            if (a[3]) (void)m.write_u32(static_cast<GuestAddr>(a[3]), got);
            return 0u;
        };
        f.slots[4] = [mem](Marshaler& m, const u64* a, usize) {
            const u32 n = static_cast<u32>(a[2]);
            if (mem->pos + n > mem->data.size()) mem->data.resize(mem->pos + n);
            (void)m.memory().read_bytes(static_cast<GuestAddr>(a[1]), mem->data.data() + mem->pos, n);
            mem->pos += n;
            if (a[3]) (void)m.write_u32(static_cast<GuestAddr>(a[3]), n);
            return 0u;
        };
        return s;
    }
    static std::string hex(const std::string& tag, const std::vector<u8>& b) {
        std::string r = rowf("%s bytes=%zu:", tag.c_str(), b.size());
        for (u8 c : b) r += rowf(" %02x", c);
        return r;
    }
    GuestAddr attrs(std::vector<MfAttributeStore::Item> items) {
        const GuestAddr o = out_ptr();
        EXPECT_EQ(call32("mfplat.dll", "MFCreateAttributes", {o, 0}), 0u);
        const GuestAddr a = static_cast<GuestAddr>(rd_ptr(o));
        auto obj = mgr.table().find_as<MfAttributeObject>(a);
        EXPECT_TRUE(obj);
        for (auto& it : items) obj->attrs.set(marshaler, it);
        return a;
    }
    static MfAttributeStore::Item item(u32 d1, u16 vt) {
        MfAttributeStore::Item it;
        it.key = mf_guid(d1, 0x3333, 0x4c4c, 0x9d, 0x9d, 1, 2, 3, 4, 5, 6);
        it.vt = vt;
        return it;
    }
    std::vector<MfAttributeStore::Item> three() {
        auto a = item(0x7a1c0703, kVtUi4);
        a.u32v = 7;
        auto b = item(0x7a1c0704, kVtLpwstr);
        b.str = u"ab";
        auto c = item(0x7a1c0705, kVtBlob);
        c.blob = {1, 2, 3};
        return {a, b, c};
    }
    /// "<tag> count -> 00000000 N" and "<tag> {key} -> 00000000 value" for
    /// the probe's own keys, as dump_attrs prints them.
    std::multiset<std::string> attr_rows(const std::string& tag, GuestAddr a) {
        std::multiset<std::string> rows;
        auto obj = mgr.table().find_as<MfAttributeObject>(a);
        const auto items = obj->attrs.items();
        rows.insert(rowf("%s count -> 00000000 %zu", tag.c_str(), items.size()));
        for (const auto& it : items) {
            std::string v;
            switch (it.vt) {
                case kVtUi4: v = rowf("u32=%u", it.u32v); break;
                case kVtUi8: v = rowf("u64=%u,%u", static_cast<u32>(it.u64v >> 32), static_cast<u32>(it.u64v)); break;
                case kVtR8: v = rowf("dbl=%.6g", it.dbl); break;
                case kVtClsid: v = "guid=unnamed"; break;
                case kVtLpwstr: v = rowf("str len=%zu", it.str.size()); break;
                case kVtBlob: v = rowf("blob len=%zu", it.blob.size()); break;
                case kVtUnknown: v = "unknown"; break;
                default: v = rowf("vt=%u", it.vt); break;
            }
            rows.insert(rowf("%s %s -> 00000000 %s", tag.c_str(), key_name(it.key).c_str(), v.c_str()));
        }
        return rows;
    }
    std::multiset<std::string> recorded_attr_rows(const std::string& tag) {
        std::multiset<std::string> rows;
        for (const auto& l : more())
            if (l.rfind(tag + " count ->", 0) == 0 || l.rfind(tag + " {", 0) == 0) rows.insert(l);
        return rows;
    }
};

TEST_P(MfM7InventoryMore, SerializeRowsReplay) {
    load_modules(true);
    auto ser = [&](GuestAddr a, u32 opts, GuestAddr st) {
        return call32("mfplat.dll", "MFSerializeAttributesToStream", {a, opts, st});
    };
    auto des = [&](GuestAddr a, u32 opts, GuestAddr st) {
        return call32("mfplat.dll", "MFDeserializeAttributesFromStream", {a, opts, st});
    };
    const GuestAddr a = attrs(three());
    auto m1 = std::make_shared<Mem>();
    const GuestAddr s1 = mem_stream(m1);
    EXPECT_EQ(rowf("ser 3 items -> %08x", ser(a, 0, s1)), more_row("ser 3 items -> "));
    EXPECT_EQ(rowf("ser 3 items pos=%llu", (unsigned long long)m1->pos), more_row("ser 3 items pos="));
    EXPECT_EQ(hex("ser 3 items", m1->data), more_row("ser 3 items bytes="));
    EXPECT_EQ(rowf("MFSerializeAttributesToStream(3 items, 0) -> 00000000 bytes=%zu", m1->data.size()),
              recorded("MFSerializeAttributesToStream(3 items, 0) -> "));

    const GuestAddr e = attrs({});
    auto m2 = std::make_shared<Mem>();
    EXPECT_EQ(rowf("ser empty -> %08x", ser(e, 0, mem_stream(m2))), more_row("ser empty -> "));
    EXPECT_EQ(hex("ser empty", m2->data), more_row("ser empty bytes="));
    {
        auto obj = mgr.table().find_as<MfAttributeObject>(e);
        auto u = item(0x7a1c0706, kVtUi8);
        u.u64v = 0x1122334455667788ull;
        auto d = item(0x7a1c0707, kVtR8);
        d.dbl = 1.5;
        auto g = item(0x7a1c0708, kVtClsid);
        g.guid = three()[0].key;
        for (auto& it : {u, d, g}) obj->attrs.set(marshaler, it);
    }
    auto m3 = std::make_shared<Mem>();
    EXPECT_EQ(rowf("ser u64 dbl guid -> %08x", ser(e, 0, mem_stream(m3))), more_row("ser u64 dbl guid -> "));
    EXPECT_EQ(hex("ser u64 dbl guid", m3->data), more_row("ser u64 dbl guid bytes="));

    // Written at the stream's position; read back from it.
    auto m4 = std::make_shared<Mem>();
    m4->data.assign(5, 0xee);
    m4->pos = 5;
    const GuestAddr s4 = mem_stream(m4);
    EXPECT_EQ(rowf("ser at 5 -> %08x", ser(e, 0, s4)), more_row("ser at 5 -> "));
    EXPECT_EQ(rowf("ser at 5 pos=%llu", (unsigned long long)m4->pos), more_row("ser at 5 pos="));
    EXPECT_EQ(hex("ser at 5", m4->data), more_row("ser at 5 bytes="));
    m4->pos = 5;
    auto k1 = item(0x7a1c0703, kVtUi4);
    k1.u32v = 99;
    const GuestAddr b = attrs({k1});
    EXPECT_EQ(rowf("des at 5 -> %08x", des(b, 0, s4)), more_row("des at 5 -> "));
    EXPECT_EQ(rowf("des at 5 pos=%llu", (unsigned long long)m4->pos), more_row("des at 5 pos="));
    {
        // "des at 5 {..0706} -> u64=287454020,1432778632" etc.
        auto got = attr_rows("des at 5", b);
        auto want = recorded_attr_rows("des at 5");
        EXPECT_EQ(got.size(), want.size());
        EXPECT_EQ(got.count("des at 5 count -> 00000000 3"), 1u);
        for (const auto& r : want) EXPECT_EQ(got.count(r), 1u) << r;
    }

    // IUnknown items: left out without BYREF.
    {
        auto obj = mgr.table().find_as<MfAttributeObject>(a);
        auto u = item(0x7a1c0706, kVtUnknown);
        u.punk = e;
        obj->attrs.set(marshaler, u);
    }
    auto m5 = std::make_shared<Mem>();
    EXPECT_EQ(rowf("ser IUnknown 0 -> %08x", ser(a, 0, mem_stream(m5))), more_row("ser IUnknown 0 -> "));
    EXPECT_EQ(rowf("ser IUnknown 0 pos=%llu", (unsigned long long)m5->pos), more_row("ser IUnknown 0 pos="));
    EXPECT_EQ(rowf("MFSerializeAttributesToStream(4 items incl. IUnknown, 0) -> 00000000 bytes=%zu", m5->data.size()),
              recorded("MFSerializeAttributesToStream(4 items incl. IUnknown, 0) -> "));
    // Deviation (M7 rows): Windows writes each IUnknown with
    // CoMarshalInterface ("ser IUnknown BYREF -> 00000000 pos=213"); Vitreo's
    // ole32 has no CoMarshalInterface, so the call is refused and nothing is
    // written.
    auto m6 = std::make_shared<Mem>();
    EXPECT_EQ(ser(a, 1, mem_stream(m6)), E_NOTIMPL_V);
    EXPECT_TRUE(m6->data.empty());
    EXPECT_EQ(more_row("ser IUnknown BYREF -> "), "ser IUnknown BYREF -> 00000000");
    {
        auto obj = mgr.table().find_as<MfAttributeObject>(a);
        obj->attrs.erase(marshaler, item(0x7a1c0706, kVtUnknown).key);
    }
    auto m7 = std::make_shared<Mem>();
    const GuestAddr s7 = mem_stream(m7);
    EXPECT_EQ(rowf("ser BYREF no IUnknown -> %08x", ser(a, 1, s7)), more_row("ser BYREF no IUnknown -> "));
    EXPECT_EQ(hex("ser BYREF no IUnknown", m7->data), more_row("ser BYREF no IUnknown bytes="));
    EXPECT_EQ(rowf("MFSerializeAttributesToStream(UNKNOWN_BYREF) -> %08x", 0u),
              recorded("MFSerializeAttributesToStream(UNKNOWN_BYREF) -> "));
    m7->pos = 0;
    const GuestAddr u1 = attrs({});
    EXPECT_EQ(rowf("des BYREF no IUnknown -> %08x", des(u1, 1, s7)), more_row("des BYREF no IUnknown -> "));
    EXPECT_EQ(rowf("des BYREF no IUnknown pos=%llu", (unsigned long long)m7->pos), more_row("des BYREF no IUnknown pos="));
    // A plain stream read with BYREF: the items land, the missing count fails.
    auto m8 = std::make_shared<Mem>();
    const GuestAddr s8 = mem_stream(m8);
    ASSERT_EQ(ser(a, 0, s8), 0u);
    m8->pos = 0;
    const GuestAddr u2 = attrs({});
    EXPECT_EQ(rowf("des plain with BYREF -> %08x", des(u2, 1, s8)), more_row("des plain with BYREF -> "));
    EXPECT_EQ(rowf("des plain with BYREF pos=%llu", (unsigned long long)m8->pos), more_row("des plain with BYREF pos="));
    EXPECT_EQ(attr_rows("des plain with BYREF", u2), recorded_attr_rows("des plain with BYREF"));
    // The probe's original round trip.
    m8->pos = 0;
    const GuestAddr u3 = attrs({});
    EXPECT_EQ(rowf("MFDeserializeAttributesFromStream -> %08x", des(u3, 0, s8)),
              recorded("MFDeserializeAttributesFromStream -> "));
    {
        std::multiset<std::string> want;
        for (const auto& l : section())
            if (l.rfind("deserialized ", 0) == 0) want.insert(l);
        EXPECT_EQ(attr_rows("deserialized", u3), want);
    }

    // Hand-made streams.
    {
        MfAttributeStore z(mgr.runtime());
        std::vector<u8> ok = z.to_blob_bytes();
        const u32 n = static_cast<u32>(ok.size());
        std::vector<u8> bytes(4);
        std::memcpy(bytes.data(), &n, 4);
        bytes.insert(bytes.end(), ok.begin(), ok.end());
        auto mm = std::make_shared<Mem>();
        mm->data = bytes;
        auto k5 = item(0x7a1c0703, kVtUi4);
        k5.u32v = 5;
        const GuestAddr t = attrs({k5});
        EXPECT_EQ(rowf("des size 8 empty blob -> %08x", des(t, 0, mem_stream(mm))), more_row("des size 8 empty blob -> "));
        EXPECT_EQ(rowf("des size 8 empty blob pos=%llu", (unsigned long long)mm->pos),
                  more_row("des size 8 empty blob pos="));
        EXPECT_EQ(attr_rows("des size 8 empty blob", t), recorded_attr_rows("des size 8 empty blob"));
        const GuestAddr t2 = attrs({k5});
        auto big = std::make_shared<Mem>();
        big->data = {0x40, 0, 0, 0, 'I', 'K', 'A', 'M', 0, 0, 0, 0};
        EXPECT_EQ(rowf("des prefix 64 of 8 -> %08x", des(t2, 0, mem_stream(big))), more_row("des prefix 64 of 8 -> "));
        EXPECT_EQ(rowf("des prefix 64 of 8 pos=%llu", (unsigned long long)big->pos), more_row("des prefix 64 of 8 pos="));
        EXPECT_EQ(attr_rows("des prefix 64 of 8", t2), recorded_attr_rows("des prefix 64 of 8"));
        auto zero = std::make_shared<Mem>();
        zero->data = {0, 0, 0, 0};
        EXPECT_EQ(rowf("des prefix 0 -> %08x", des(t2, 0, mem_stream(zero))), more_row("des prefix 0 -> "));
        auto three_b = std::make_shared<Mem>();
        three_b->data = {8, 0, 0};
        EXPECT_EQ(rowf("des 3 bytes -> %08x", des(t2, 0, mem_stream(three_b))), more_row("des 3 bytes -> "));
        auto empty = std::make_shared<Mem>();
        EXPECT_EQ(rowf("MFDeserializeAttributesFromStream(empty stream) -> %08x", des(t2, 0, mem_stream(empty))),
                  recorded("MFDeserializeAttributesFromStream(empty stream) -> "));
    }
    EXPECT_EQ(rowf("MFSerializeAttributesToStream(NULL stream) -> %08x", ser(a, 0, 0)),
              recorded("MFSerializeAttributesToStream(NULL stream) -> "));
    (void)ser(0, 0, mem_stream(std::make_shared<Mem>()));
    EXPECT_TRUE(pending_av());  // "ser NULL attributes: exception c0000005"
    clear_pending();
    EXPECT_EQ(more_row("ser NULL attributes"), "ser NULL attributes: exception c0000005");
}

TEST_P(MfM7InventoryMore, ValidateRowsReplay) {
    load_modules(true);
    using namespace mfguid;
    const MfGuid other = mf_guid(0x7a1c0709, 0x3333, 0x4c4c, 0x9d, 0x9d, 1, 2, 3, 4, 5, 6);
    const GuestAddr blk = alloc(2048);
    auto zero = [&] { fill(blk, 2048, 0); };
    auto bmi = [&](u32 at, u32 size, u16 bits, u32 comp, u32 used) {
        zero();
        put32(blk + at, size);
        put32(blk + at + 4, 176);
        put32(blk + at + 8, 144);
        ASSERT_TRUE(memory.write_u16(blk + at + 12, 1).is_ok());
        ASSERT_TRUE(memory.write_u16(blk + at + 14, bits).is_ok());
        put32(blk + at + 16, comp);
        put32(blk + at + 32, used);
    };
    auto v = [&](const MfGuid& g, GuestAddr b, u32 cb) {
        const GuestAddr gp = put_guid(g);
        std::vector<u64> args;
        if (is64) {
            args = {gp, b, cb};
        } else {
            u32 d[4];
            std::memcpy(d, &g, 16);
            args = {d[0], d[1], d[2], d[3], b, cb};
        }
        return call32("mfplat.dll", "MFValidateMediaTypeSize", args);
    };
    auto check = [&](const std::string& tag, const MfGuid& g, GuestAddr b, u32 cb) {
        EXPECT_EQ(rowf("%s -> %08x", tag.c_str(), v(g, b, cb)), more_row(tag + " -> "));
    };
    // The first round's zero-filled blocks.
    zero();
    struct Z { const char* n; MfGuid g; u32 sz; };
    for (const Z& z : {Z{"FORMAT_VideoInfo 87", FORMAT_VideoInfo, 87}, Z{"FORMAT_VideoInfo 88", FORMAT_VideoInfo, 88},
                       Z{"FORMAT_VideoInfo2 111", FORMAT_VideoInfo2, 111}, Z{"FORMAT_VideoInfo2 112", FORMAT_VideoInfo2, 112},
                       Z{"FORMAT_WaveFormatEx 17", FORMAT_WaveFormatEx, 17}, Z{"FORMAT_WaveFormatEx 18", FORMAT_WaveFormatEx, 18},
                       Z{"FORMAT_MPEGVideo 99", FORMAT_MPEGVideo, 99}, Z{"FORMAT_MPEGVideo 100", FORMAT_MPEGVideo, 100},
                       Z{"FORMAT_MPEG2Video 131", FORMAT_MPEG2Video, 131}, Z{"FORMAT_MPEG2Video 132", FORMAT_MPEG2Video, 132},
                       Z{"FORMAT_MFVideoFormat 135", FORMAT_MFVideoFormat, 135},
                       Z{"FORMAT_MFVideoFormat 136", FORMAT_MFVideoFormat, 136}, Z{"GUID_NULL 0", MfGuid{}, 0},
                       Z{"GUID_NULL 4", MfGuid{}, 4}}) {
        const std::string tag = rowf("MFValidateMediaTypeSize(%s)", z.n);
        EXPECT_EQ(rowf("%s -> %08x", tag.c_str(), v(z.g, blk, z.sz)), recorded(tag + " -> "));
    }
    EXPECT_EQ(rowf("MFValidateMediaTypeSize(FORMAT_VideoInfo, NULL, 88) -> %08x", v(FORMAT_VideoInfo, 0, 88)),
              recorded("MFValidateMediaTypeSize(FORMAT_VideoInfo, NULL, 88) -> "));
    EXPECT_EQ(rowf("MFValidateMediaTypeSize(FORMAT_VideoInfo, NULL, 0) -> %08x", v(FORMAT_VideoInfo, 0, 0)),
              recorded("MFValidateMediaTypeSize(FORMAT_VideoInfo, NULL, 0) -> "));
    // Valid blocks.
    bmi(48, 40, 32, 0, 0);
    check("validate VIH biSize 40 cb 88", FORMAT_VideoInfo, blk, 88);
    check("validate VIH biSize 40 cb 87", FORMAT_VideoInfo, blk, 87);
    check("validate VIH biSize 40 cb 200", FORMAT_VideoInfo, blk, 200);
    bmi(48, 44, 32, 0, 0);
    check("validate VIH biSize 44 cb 88", FORMAT_VideoInfo, blk, 88);
    check("validate VIH biSize 44 cb 92", FORMAT_VideoInfo, blk, 92);
    bmi(48, 39, 32, 0, 0);
    check("validate VIH biSize 39 cb 88", FORMAT_VideoInfo, blk, 88);
    bmi(48, 40, 0, 0, 0);
    put32(blk + 52, 0);
    put32(blk + 56, 0);
    check("validate VIH biSize 40 empty cb 88", FORMAT_VideoInfo, blk, 88);
    bmi(48, 40, 8, 0, 0);
    check("validate VIH 8 bit clrUsed 0 cb 88", FORMAT_VideoInfo, blk, 88);
    check("validate VIH 8 bit clrUsed 0 cb 1112", FORMAT_VideoInfo, blk, 1112);
    bmi(48, 40, 8, 0, 16);
    check("validate VIH 8 bit clrUsed 16 cb 88", FORMAT_VideoInfo, blk, 88);
    check("validate VIH 8 bit clrUsed 16 cb 152", FORMAT_VideoInfo, blk, 152);
    bmi(48, 40, 32, 3, 0);
    check("validate VIH bitfields cb 88", FORMAT_VideoInfo, blk, 88);
    check("validate VIH bitfields cb 100", FORMAT_VideoInfo, blk, 100);
    bmi(72, 40, 32, 0, 0);
    check("validate VIH2 biSize 40 cb 112", FORMAT_VideoInfo2, blk, 112);
    check("validate VIH2 biSize 40 cb 111", FORMAT_VideoInfo2, blk, 111);
    bmi(72, 44, 32, 0, 0);
    check("validate VIH2 biSize 44 cb 112", FORMAT_VideoInfo2, blk, 112);
    check("validate VIH2 biSize 44 cb 116", FORMAT_VideoInfo2, blk, 116);
    bmi(48, 40, 12, 0x3231564E, 0);
    check("validate MPEG1 seq 0 cb 100", FORMAT_MPEGVideo, blk, 100);
    check("validate MPEG1 seq 0 cb 96", FORMAT_MPEGVideo, blk, 96);
    put32(blk + 92, 8);
    check("validate MPEG1 seq 8 cb 100", FORMAT_MPEGVideo, blk, 100);
    check("validate MPEG1 seq 8 cb 104", FORMAT_MPEGVideo, blk, 104);
    bmi(72, 40, 12, 0x3231564E, 0);
    check("validate MPEG2 seq 0 cb 136", FORMAT_MPEG2Video, blk, 136);
    check("validate MPEG2 seq 0 cb 132", FORMAT_MPEG2Video, blk, 132);
    put32(blk + 116, 8);
    check("validate MPEG2 seq 8 cb 136", FORMAT_MPEG2Video, blk, 136);
    check("validate MPEG2 seq 8 cb 140", FORMAT_MPEG2Video, blk, 140);
    zero();
    put32(blk, 136);
    check("validate MFVF dwSize 136 cb 136", FORMAT_MFVideoFormat, blk, 136);
    put32(blk, 200);
    check("validate MFVF dwSize 200 cb 136", FORMAT_MFVideoFormat, blk, 136);
    put32(blk, 136);
    put32(blk + 164, 4);
    check("validate MFVF 4 palette cb 136", FORMAT_MFVideoFormat, blk, 136);
    check("validate MFVF 4 palette cb 148", FORMAT_MFVideoFormat, blk, 148);
    zero();
    for (u32 k = 172; k <= 180; k += 4) {
        put32(blk, k);
        check(rowf("validate MFVF dwSize %u cb %u", k, k), FORMAT_MFVideoFormat, blk, k);
    }
    put32(blk, 176);
    check("validate MFVF dwSize 176 cb 200", FORMAT_MFVideoFormat, blk, 200);
    put32(blk, 200);
    check("validate MFVF dwSize 200 cb 176", FORMAT_MFVideoFormat, blk, 176);
    put32(blk, 0);
    check("validate MFVF dwSize 0 cb 176", FORMAT_MFVideoFormat, blk, 176);
    put32(blk, 176);
    put32(blk + 164, 4);
    check("validate MFVF 4 palette cb 176", FORMAT_MFVideoFormat, blk, 176);
    put32(blk, 188);
    check("validate MFVF 4 palette dwSize 188 cb 188", FORMAT_MFVideoFormat, blk, 188);
    zero();
    ASSERT_TRUE(memory.write_u16(blk + 16, 4).is_ok());
    check("validate WFX cbSize 4 cb 18", FORMAT_WaveFormatEx, blk, 18);
    check("validate WFX cbSize 4 cb 22", FORMAT_WaveFormatEx, blk, 22);
    ASSERT_TRUE(memory.write_u16(blk, 1).is_ok());
    ASSERT_TRUE(memory.write_u16(blk + 16, 0).is_ok());
    check("validate WFX PCM cb 16", FORMAT_WaveFormatEx, blk, 16);
    check("validate WFX NULL cb 18", FORMAT_WaveFormatEx, 0, 18);
    check("validate other GUID cb 4", other, blk, 4);
    check("validate other GUID NULL 0", other, 0, 0);
    check("validate GUID_NULL NULL 0", MfGuid{}, 0, 0);
}

TEST_P(MfM7InventoryMore, BitMapInfoHeaderRowsReplay) {
    load_modules(true);
    const GuestAddr b = alloc(40 + 1024);
    auto header = [&](u32 size, i32 h, u16 bits, u32 comp, u32 used) {
        fill(b, 40 + 1024, 0);
        put32(b, size);
        put32(b + 4, 176);
        put32(b + 8, static_cast<u32>(h));
        ASSERT_TRUE(memory.write_u16(b + 12, 1).is_ok());
        ASSERT_TRUE(memory.write_u16(b + 14, bits).is_ok());
        put32(b + 16, comp);
        put32(b + 32, used);
    };
    // (bmih, cb, parx, pary, interlace, flags, fpsn, fpsd, maxbitrate, out)
    auto ex = [&](GuestAddr hdr, u32 cb, u32 px, u32 py, u32 il, u64 fl, u32 fn, u32 fd, u32 br, GuestAddr out) {
        std::vector<u64> args{hdr, cb, px, py, il};
        if (is64) {
            args.push_back(fl);
        } else {
            args.push_back(fl & 0xFFFFFFFFu);
            args.push_back(fl >> 32);
        }
        for (u64 x : {u64{fn}, u64{fd}, u64{br}, u64{out}}) args.push_back(x);
        return call32("mfplat.dll", "MFCreateVideoMediaTypeFromBitMapInfoHeaderEx", args);
    };
    auto typed = [&](const std::string& tag, bool first_round, u32 cb, u32 px, u32 py, u32 il, u64 fl, u32 fn, u32 fd,
                     u32 br) {
        SCOPED_TRACE(tag);
        const GuestAddr o = out_ptr();
        const u32 hr = ex(b, cb, px, py, il, fl, fn, fd, br, o);
        EXPECT_EQ(type_rows(tag, hr, o), first_round ? recorded_rows(tag) : more_rows(tag));
    };
    auto set_or_null = [&](const std::string& tag, u32 cb, u32 px, u32 py, u32 il, u64 fl, u32 fn, u32 fd) {
        const GuestAddr o = out_ptr();
        const u32 hr = ex(b, cb, px, py, il, fl, fn, fd, 0, o);
        const GuestAddr t = hr == 0 ? static_cast<GuestAddr>(rd_ptr(o)) : 0;
        EXPECT_EQ(rowf("%s -> %08x %s", tag.c_str(), hr, t ? "set" : "null"), more_row(tag + " -> "));
        if (t) (void)mgr.table().release(marshaler, t);
    };
    header(40, 144, 32, 0, 0);
    typed("BitMapInfoHeaderEx RGB32 176x144", true, 40, 1, 1, 2, 0, 30, 1, 0);
    typed("BmihEx max bitrate 1000000", false, 40, 1, 1, 2, 0, 30, 1, 1000000);
    typed("BmihEx fps 0/0", false, 40, 1, 1, 2, 0, 0, 0, 0);
    typed("BmihEx par 0 interlace unknown", false, 40, 0, 0, 0, 0, 30, 1, 0);
    typed("BmihEx par 4:3 interleaved 30000/1001", false, 40, 4, 3, 3, 0, 30000, 1001, 0);
    typed("BmihEx flags PanScanEnabled", false, 40, 1, 1, 2, 0x20000, 30, 1, 0);
    typed("BmihEx flags BottomUpLinearRep", false, 40, 1, 1, 2, 0x80000, 30, 1, 0);
    typed("BmihEx par 0/0", false, 40, 0, 0, 2, 0, 30, 1, 0);
    typed("BmihEx interlace unknown", false, 40, 1, 1, 0, 0, 30, 1, 0);
    typed("BmihEx fps 0/1", false, 40, 1, 1, 2, 0, 0, 1, 0);
    set_or_null("BmihEx par 0/1", 40, 0, 1, 2, 0, 30, 1);
    set_or_null("BmihEx interlace mixed", 40, 1, 1, 7, 0, 30, 1);
    set_or_null("BmihEx interlace 99", 40, 1, 1, 99, 0, 30, 1);
    set_or_null("BmihEx fps 30/0", 40, 1, 1, 2, 0, 30, 0);
    struct F { const char* n; u64 f; };
    for (const F& f : {F{"PAD_TO_4x3", 1}, F{"PAD_TO_16x9", 2}, F{"SrcContentHint16x9", 4}, F{"DigitallyProtected", 0x40},
                       F{"AnalogProtected", 0x20}, F{"LowerFieldFirst", 0x10000}, F{"FieldRepeatCountMask", 0xE00},
                       F{"ProgressiveContent", 0x40000}, F{"0x8000000000000000", 0x8000000000000000ull}})
        typed(rowf("BmihEx flags %s", f.n), false, 40, 1, 1, 2, f.f, 30, 1, 0);
    put32(b + 20, 5000);
    {
        const GuestAddr o = out_ptr();
        ASSERT_EQ(ex(b, 40, 1, 1, 2, 0, 30, 1, 0, o), 0u);
        auto t = mgr.table().find_as<MfMediaTypeObject>(static_cast<GuestAddr>(rd_ptr(o)));
        EXPECT_EQ(rowf("BmihEx biSizeImage 5000 MF_MT_SAMPLE_SIZE -> 00000000 u32=%u",
                       t->attrs.get_u32(mfguid::MF_MT_SAMPLE_SIZE).value_or(0)),
                  more_row("BmihEx biSizeImage 5000 MF_MT_SAMPLE_SIZE -> "));
        (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(o)));
    }
    header(40, -144, 32, 0, 0);
    typed("BmihEx RGB32 176x-144", false, 40, 1, 1, 2, 0, 30, 1, 0);
    header(40, 144, 32, 0, 0);
    set_or_null("BmihEx cb 44 biSize 40", 44, 1, 1, 2, 0, 30, 1);
    header(44, 144, 32, 0, 0);
    set_or_null("BmihEx cb 40 biSize 44", 40, 1, 1, 2, 0, 30, 1);
    header(40, 144, 8, 0, 4);
    set_or_null("BmihEx RGB8 4 colours cb 40", 40, 1, 1, 2, 0, 30, 1);
    typed("BmihEx RGB8 4 colours cb 56", false, 56, 1, 1, 2, 0, 30, 1, 0);
    header(40, 144, 32, 0x5A5A5A5A /* 'ZZZZ' */, 0);
    {
        // guid_value names no FourCC subtype; the row's value is
        // "guid=fourcc-ZZZZ": compare that one row by hand.
        const GuestAddr o = out_ptr();
        const u32 hr = ex(b, 40, 1, 1, 2, 0, 30, 1, 0, o);
        auto rows = type_rows("BmihEx FourCC ZZZZ", hr, o);
        auto want = more_rows("BmihEx FourCC ZZZZ");
        rows.erase("BmihEx FourCC ZZZZ MF_MT_SUBTYPE -> 00000000 guid=unnamed");
        want.erase("BmihEx FourCC ZZZZ MF_MT_SUBTYPE -> 00000000 guid=fourcc-ZZZZ");
        EXPECT_EQ(rows, want);
    }
    header(40, 144, 12, 0x3231564E, 0);
    typed("BitMapInfoHeaderEx NV12 176x144", true, 40, 1, 1, 2, 0, 30, 1, 0);
    EXPECT_EQ(rowf("BitMapInfoHeaderEx short size -> %08x", ex(b, 20, 1, 1, 2, 0, 30, 1, 0, out_ptr())),
              recorded("BitMapInfoHeaderEx short size -> "));
    EXPECT_EQ(rowf("BmihEx NULL header -> %08x", ex(0, 40, 1, 1, 2, 0, 30, 1, 0, out_ptr())),
              more_row("BmihEx NULL header -> "));
    EXPECT_EQ(rowf("BmihEx NULL out -> %08x", ex(b, 40, 1, 1, 2, 0, 30, 1, 0, 0)), more_row("BmihEx NULL out -> "));
    // The non-Ex form: E_FAIL whatever it is given.
    auto plain = [&](GuestAddr hdr, GuestAddr out) {
        std::vector<u64> args{hdr, 1, 1, 2};
        auto q = [&](u64 v) {
            if (is64) {
                args.push_back(v);
            } else {
                args.push_back(v & 0xFFFFFFFFu);
                args.push_back(v >> 32);
            }
        };
        q(0);
        q(30);
        q(1);
        args.push_back(0);
        args.push_back(out);
        return call32("mfplat.dll", "MFCreateVideoMediaTypeFromBitMapInfoHeader", args);
    };
    header(40, 144, 32, 0, 0);
    const GuestAddr po = out_ptr();
    EXPECT_EQ(rowf("BitMapInfoHeader RGB32 176x144 -> %08x %s", plain(b, po), untouched_ptr(po) || !rd_ptr(po) ? "null" : "set"),
              recorded("BitMapInfoHeader RGB32 176x144 -> "));
    EXPECT_EQ(rowf("Bmih NULL header -> %08x", plain(0, po)), more_row("Bmih NULL header -> "));
    EXPECT_EQ(rowf("Bmih NULL out -> %08x", plain(b, 0)), more_row("Bmih NULL out -> "));
}

TEST_P(MfM7InventoryMore, FromRepresentationRowsReplay) {
    load_modules(true);
    const GuestAddr to = out_ptr();
    ASSERT_EQ(call32("mfplat.dll", "MFCreateMediaType", {to}), 0u);
    const GuestAddr nv12 = static_cast<GuestAddr>(rd_ptr(to));
    {
        auto o = mgr.table().find_as<MfMediaTypeObject>(nv12);
        o->attrs.set_guid(marshaler, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        o->attrs.set_guid(marshaler, mfguid::MF_MT_SUBTYPE, mft::MFVideoFormat_NV12);
        o->attrs.set_u64(marshaler, mfguid::MF_MT_FRAME_SIZE, (u64{176} << 32) | 144);
        o->attrs.set_u64(marshaler, mfguid::MF_MT_FRAME_RATE, (u64{30} << 32) | 1);
    }
    // The probe passes IMFMediaType::GetRepresentation(AM_MEDIA_TYPE_REPRESENTATION).
    const GuestAddr ao = out_ptr();
    ASSERT_EQ(mgr.types().create_am_media_type(marshaler, nv12, mfguid::FORMAT_VideoInfo, ao), 0u);
    const GuestAddr am = static_cast<GuestAddr>(rd_ptr(ao));
    auto rep = [&](const MfGuid& g, GuestAddr pv, GuestAddr out) {
        if (is64) return call32("mfplat.dll", "MFCreateMediaTypeFromRepresentation", {put_guid(g), pv, out});
        u32 d[4];
        std::memcpy(d, &g, 16);
        return call32("mfplat.dll", "MFCreateMediaTypeFromRepresentation", {d[0], d[1], d[2], d[3], pv, out});
    };
    const std::string tag = "FromRepresentation(AM_MEDIA_TYPE of NV12)";
    const GuestAddr o = out_ptr();
    const u32 hr = rep(mfguid::AM_MEDIA_TYPE_REPRESENTATION, am, o);
    EXPECT_EQ(type_rows(tag, hr, o), recorded_rows(tag));
    EXPECT_EQ(rowf("FromRepresentation(unknown representation GUID) -> %08x", rep(mfguid::FORMAT_VideoInfo, am, out_ptr())),
              recorded("FromRepresentation(unknown representation GUID) -> "));
    EXPECT_EQ(rowf("FromRepresentation(NULL representation) -> %08x",
                   rep(mfguid::AM_MEDIA_TYPE_REPRESENTATION, 0, out_ptr())),
              recorded("FromRepresentation(NULL representation) -> "));
    (void)mf_free_representation(mgr.runtime(), marshaler, mfguid::AM_MEDIA_TYPE_REPRESENTATION, am);
    (void)mgr.table().release(marshaler, nv12);
}

TEST_P(MfM7InventoryMore, MediaTypeFromPropertiesRowsReplay) {
    load_modules(true);
    // A bare IUnknown that logs its QueryInterface IIDs.
    const GuestAddr u = make_fake();
    std::vector<MfGuid> asked;
    fake(u).slots[0] = [&asked](Marshaler& m, const u64* a, usize) {
        MfGuid g{};
        (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), g);
        asked.push_back(g);
        (void)m.write_ptr(static_cast<GuestAddr>(a[2]), 0);
        return 0x80004002u;
    };
    const GuestAddr o = out_ptr();
    const u32 hr = call32("mfplat.dll", "MFCreateMediaTypeFromProperties", {u, o});
    std::string qi;
    for (const auto& g : asked) qi += (qi.empty() ? "" : ",") + key_name(g);
    EXPECT_EQ(rowf("MFCreateMediaTypeFromProperties(logging IUnknown) -> %08x %s qi=%s refs=%u", hr,
                   rd_ptr(o) ? "set" : "null", qi.c_str(), fake_refs(u)),
              more_row("MFCreateMediaTypeFromProperties(logging IUnknown) -> "));
    EXPECT_EQ(rowf("MFCreateMediaTypeFromProperties(NULL) -> %08x",
                   call32("mfplat.dll", "MFCreateMediaTypeFromProperties", {0, out_ptr()})),
              more_row("MFCreateMediaTypeFromProperties(NULL) -> "));
    EXPECT_EQ(rowf("MFCreateMediaTypeFromProperties(store, NULL) -> %08x",
                   call32("mfplat.dll", "MFCreateMediaTypeFromProperties", {make_fake(), 0})),
              more_row("MFCreateMediaTypeFromProperties(store, NULL) -> "));
    // An IMFAttributes (Vitreo's own) answers neither interface.
    const GuestAddr ao = out_ptr();
    ASSERT_EQ(call32("mfplat.dll", "MFCreateAttributes", {ao, 0}), 0u);
    const GuestAddr t = out_ptr();
    EXPECT_EQ(rowf("MFCreateMediaTypeFromProperties(IMFAttributes) -> %08x %s",
                   call32("mfplat.dll", "MFCreateMediaTypeFromProperties", {static_cast<GuestAddr>(rd_ptr(ao)), t}),
                   rd_ptr(t) ? "set" : "null"),
              more_row("MFCreateMediaTypeFromProperties(IMFAttributes) -> "));
}

TEST_P(MfM7InventoryMore, CombineSplitRowsReplay) {
    load_modules(true);
    auto sample = [&](i64 t, i64 d, u32 len) -> GuestAddr {
        const GuestAddr so = out_ptr(), bo = out_ptr();
        EXPECT_EQ(mgr.samples().create(marshaler, so), 0u);
        EXPECT_EQ(mgr.buffers().create_memory(marshaler, len, bo), 0u);
        const GuestAddr s = static_cast<GuestAddr>(rd_ptr(so)), buf = static_cast<GuestAddr>(rd_ptr(bo));
        EXPECT_EQ(mgr.buffers().set_current_length_any(marshaler, buf, len), 0u);
        auto o = mgr.samples().find(s);
        if (t >= 0) {
            o->add_buffer(marshaler, buf);
            o->set_sample_time(t);
            o->set_sample_duration(d);
        }
        (void)mgr.table().release(marshaler, buf);
        return s;
    };
    auto facts = [&](const std::string& tag, GuestAddr s) {
        auto o = mgr.samples().find(s);
        u32 total = 0;
        (void)o->total_length(marshaler, total);
        return rowf("%s: buffers=%zu length=%u time=%lld duration=%lld", tag.c_str(), o->buffers().size(), total,
                    (long long)o->sample_time().value_or(-1), (long long)o->sample_duration().value_or(-1));
    };
    const GuestAddr merged = alloc(4);
    auto combine = [&](GuestAddr x, GuestAddr y, u32 cap) {
        put32(merged, 7);
        const u32 hr = call32("mfplat.dll", "MFCombineSamples", {x, y, cap, merged});
        return std::make_pair(hr, rd32(merged));
    };
    const GuestAddr outs = alloc(32), count = alloc(4);
    auto split = [&](GuestAddr x, u32 max) {
        fill(outs, 32, 0);
        put32(count, 0xCC);
        const u32 hr = call32("mfplat.dll", "MFSplitSample", {x, outs, max, count});
        return std::make_pair(hr, rd32(count));
    };
    auto out_at = [&](u32 i) { return static_cast<GuestAddr>(rd_ptr(outs + i * ptr_size())); };
    auto attrs_count = [&](GuestAddr x) { return mgr.samples().find(x)->attrs.items().size(); };

    // The first round.
    const GuestAddr a = sample(0, 100000, 100), b = sample(100000, 100000, 60);
    auto [h1, m1] = combine(a, b, 1000);
    EXPECT_EQ(rowf("MFCombineSamples(a, b, 1000 ms) -> %08x merged=%d", h1, m1), recorded("MFCombineSamples(a, b, 1000 ms) -> "));
    EXPECT_EQ(facts("combined", a), recorded("combined: "));
    const GuestAddr d = sample(200000, 100000, 10);
    auto [h2, m2] = combine(a, d, 15);
    EXPECT_EQ(rowf("MFCombineSamples(over the 15 ms cap) -> %08x merged=%d", h2, m2),
              recorded("MFCombineSamples(over the 15 ms cap) -> "));
    auto [h3, n3] = split(a, 4);
    EXPECT_EQ(rowf("MFSplitSample(combined, 4) -> %08x count=%u", h3, n3), recorded("MFSplitSample(combined, 4) -> "));
    for (u32 k = 0; k < n3; ++k) {
        EXPECT_EQ(facts(rowf("split %u", k), out_at(k)), recorded(rowf("split %u: ", k)));
        (void)mgr.table().release(marshaler, out_at(k));
    }
    auto [h4, n4] = split(b, 4);
    EXPECT_EQ(rowf("MFSplitSample(single) -> %08x count=%u identity=%s", h4, n4, n4 ? "?" : "none"),
              recorded("MFSplitSample(single) -> "));
    {
        const GuestAddr a2 = sample(0, 100000, 100), b2 = sample(100000, 100000, 60);
        (void)combine(a2, b2, 1000);
        auto [h, n] = split(a2, 1);
        EXPECT_EQ(rowf("MFSplitSample(combined, max 1) -> %08x count=%u", h, n), recorded("MFSplitSample(combined, max 1) -> "));
        EXPECT_EQ(mgr.samples().find(a2)->buffers().size(), 2u);  // nothing was split
    }

    // The second round: a gap, attributes, untimed and empty bases.
    const GuestAddr x = sample(0, 100000, 100), g = sample(500000, 100000, 20);
    {
        MfAttributeStore::Item it;
        it.key = mf_guid(0x7a1c070a, 0x3333, 0x4c4c, 0x9d, 0x9d, 1, 2, 3, 4, 5, 6);
        it.vt = kVtUi4;
        it.u32v = 3;
        mgr.samples().find(g)->attrs.set(marshaler, it);
    }
    auto [h5, m5] = combine(x, g, 1000);
    EXPECT_EQ(rowf("combine gap -> %08x merged=%d", h5, m5), more_row("combine gap -> "));
    EXPECT_EQ(facts("combine gap", x), more_row("combine gap: "));
    EXPECT_EQ(rowf("combine gap attrs count -> 00000000 %zu", attrs_count(x)), more_row("combine gap attrs count -> "));
    auto [h6, n6] = split(x, 4);
    EXPECT_EQ(rowf("split gap -> %08x count=%u", h6, n6), more_row("split gap -> "));
    for (u32 k = 0; k < n6; ++k) {
        EXPECT_EQ(facts(rowf("split gap %u", k), out_at(k)), more_row(rowf("split gap %u: ", k)));
        EXPECT_EQ(rowf("split gap %u attrs count -> 00000000 %zu", k, attrs_count(out_at(k))),
                  more_row(rowf("split gap %u attrs count -> ", k)));
        (void)mgr.table().release(marshaler, out_at(k));
    }
    const GuestAddr e = sample(-1, 0, 1);
    auto [h7, m7] = combine(e, g, 1000);
    EXPECT_EQ(rowf("combine into empty -> %08x merged=%d", h7, m7), more_row("combine into empty -> "));
    EXPECT_EQ(facts("combine into empty", e), more_row("combine into empty: "));
    {
        const GuestAddr p = sample(0, 100000, 10), q = sample(100000, 50000, 10);
        auto [h, mm] = combine(p, q, 15);
        EXPECT_EQ(rowf("combine exactly 15 ms -> %08x merged=%d", h, mm), more_row("combine exactly 15 ms -> "));
    }
    (void)call32("mfplat.dll", "MFCombineSamples", {x, g, 1000, 0});
    EXPECT_TRUE(pending_av());
    clear_pending();
    EXPECT_EQ(more_row("combine NULL merged"), "combine NULL merged: exception c0000005");
    (void)call32("mfplat.dll", "MFSplitSample", {x, outs, 4, 0});
    EXPECT_TRUE(pending_av());
    clear_pending();
    EXPECT_EQ(more_row("split NULL count"), "split NULL count: exception c0000005");

    // A base with a buffer but no time; a two-buffer sample made with
    // AddBuffer (not combined) splits into itself.
    const GuestAddr y = sample(100000, 100000, 10);
    {
        const GuestAddr nt = sample(0, 0, 10);
        auto o = mgr.samples().find(nt);
        o->reset_for_reuse(marshaler);  // no time, no duration; the buffer stays
        auto [h, mm] = combine(nt, y, 1000);
        EXPECT_EQ(rowf("combine into untimed -> %08x merged=%d", h, mm), more_row("combine into untimed -> "));
        EXPECT_EQ(facts("combine into untimed", nt), more_row("combine into untimed: "));
        const GuestAddr pair = sample(0, 100000, 10);
        mgr.samples().find(pair)->add_buffer(marshaler, o->buffers()[0]);
        auto [hs, ns] = split(pair, 4);
        EXPECT_EQ(rowf("split AddBuffer pair -> %08x count=%u", hs, ns), more_row("split AddBuffer pair -> "));
        for (u32 k = 0; k < ns; ++k) {
            EXPECT_EQ(facts(rowf("split AddBuffer pair %u", k), out_at(k)), more_row(rowf("split AddBuffer pair %u: ", k)));
            EXPECT_EQ(out_at(k), pair);
            (void)mgr.table().release(marshaler, out_at(k));
        }
    }
    const GuestAddr z0 = sample(0, 100000, 10);
    mgr.samples().find(y)->set_sample_flags(1);
    auto [h8, m8] = combine(z0, y, 1000);
    EXPECT_EQ(rowf("combine keeps y -> %08x merged=%d", h8, m8), more_row("combine keeps y -> "));
    EXPECT_EQ(facts("combine keeps y: y", y), more_row("combine keeps y: y: "));
    const GuestAddr z = sample(200000, 100000, 10);
    auto [h9, m9] = combine(z0, z, 1000);
    EXPECT_EQ(rowf("combine third -> %08x merged=%d", h9, m9), more_row("combine third -> "));
    EXPECT_EQ(facts("combine third", z0), more_row("combine third: "));
    auto [h10, n10] = split(z0, 4);
    EXPECT_EQ(rowf("split third -> %08x count=%u", h10, n10), more_row("split third -> "));
    for (u32 k = 0; k < n10; ++k) {
        EXPECT_EQ(facts(rowf("split third %u", k), out_at(k)), more_row(rowf("split third %u: ", k)));
        EXPECT_EQ(rowf("split third %u flags=%u identity=%s", k, mgr.samples().find(out_at(k))->sample_flags(),
                       out_at(k) == z0 ? "same" : "other"),
                  more_row(rowf("split third %u flags=", k)));
        (void)mgr.table().release(marshaler, out_at(k));
    }
    EXPECT_EQ(facts("after split", z0), more_row("after split: "));
}

TEST_P(MfM7InventoryMore, PropertyStoreRowsReplay) {
    load_modules(true);
    const GuestAddr o = out_ptr();
    const u32 hc = call32("mfplat.dll", "CreatePropertyStore", {o});
    const GuestAddr st = static_cast<GuestAddr>(rd_ptr(o));
    EXPECT_EQ(rowf("CreatePropertyStore -> %08x %s", hc, st ? "set" : "null"), recorded("CreatePropertyStore -> "));
    ASSERT_NE(st, 0u);
    const GuestAddr n = alloc(4);
    EXPECT_EQ(rowf("CreatePropertyStore count -> %08x %u", hr(MfIface::PropertyStore, st, 3, {n}), rd32(n)),
              recorded("CreatePropertyStore count -> "));
    // PROPERTYKEY {fmtid, pid} and a VT_UI4 PROPVARIANT.
    const GuestAddr key = alloc(20), pv = alloc(24);
    fill(key, 20, 0);
    ASSERT_TRUE(marshaler.write_struct(key, mf_guid(0x7a1c070b, 0x3333, 0x4c4c, 0x9d, 0x9d, 1, 2, 3, 4, 5, 6)).is_ok());
    put32(key + 16, 2);
    fill(pv, 24, 0);
    ASSERT_TRUE(memory.write_u16(pv, kVtUi4).is_ok());
    put32(pv + 8, 42);
    EXPECT_EQ(rowf("CreatePropertyStore SetValue -> %08x", hr(MfIface::PropertyStore, st, 6, {key, pv})),
              recorded("CreatePropertyStore SetValue -> "));
    EXPECT_EQ(rowf("CreatePropertyStore count after SetValue -> %08x %u", hr(MfIface::PropertyStore, st, 3, {n}), rd32(n)),
              recorded("CreatePropertyStore count after SetValue -> "));
    // GetValue returns it; an absent key is S_OK with VT_EMPTY (Learn).
    const GuestAddr got = alloc(24);
    fill(got, 24, 0xCC);
    EXPECT_EQ(hr(MfIface::PropertyStore, st, 5, {key, got}), 0u);
    EXPECT_EQ(memory.read_u16(got).value(), kVtUi4);
    EXPECT_EQ(rd32(got + 8), 42u);
    put32(key + 16, 3);
    fill(got, 24, 0xCC);
    EXPECT_EQ(hr(MfIface::PropertyStore, st, 5, {key, got}), 0u);
    EXPECT_EQ(memory.read_u16(got).value(), kVtEmpty);
    EXPECT_EQ(hr(MfIface::PropertyStore, st, 4, {1, alloc(20)}), 0x80070057u);  // GetAt out of range
    EXPECT_EQ(hr(MfIface::PropertyStore, st, 7), 0u);                          // Commit
    const GuestAddr q = out_ptr();
    EXPECT_EQ(rowf("CreatePropertyStore QI IID_IPropertyStore -> %08x",
                   hr(MfIface::PropertyStore, st, 0, {put_guid(kIID_IPropertyStore),
                                                      q})),
              recorded("CreatePropertyStore QI IID_IPropertyStore -> "));
    (void)mgr.table().release(marshaler, st);
    EXPECT_EQ(rowf("CreatePropertyStore QI IID_IMFAttributes -> %08x",
                   hr(MfIface::PropertyStore, st, 0, {put_guid(mft::IID_IMFAttributes), out_ptr()})),
              recorded("CreatePropertyStore QI IID_IMFAttributes -> "));
    EXPECT_EQ(rowf("CreatePropertyStore(NULL) -> %08x", call32("mfplat.dll", "CreatePropertyStore", {0})),
              recorded("CreatePropertyStore(NULL) -> "));
    // A stored IUnknown is held until the store goes.
    const GuestAddr u = make_fake();
    fill(pv, 24, 0);
    ASSERT_TRUE(memory.write_u16(pv, kVtUnknown).is_ok());
    ASSERT_TRUE(marshaler.write_ptr(pv + 8, u).is_ok());
    EXPECT_EQ(hr(MfIface::PropertyStore, st, 6, {key, pv}), 0u);
    EXPECT_EQ(fake_refs(u), 2u);
    (void)mgr.table().release(marshaler, st);
    EXPECT_EQ(fake_refs(u), 1u);
}

INSTANTIATE_TEST_SUITE_P(Bitness, MfM7InventoryMore, ::testing::Values(false, true),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

INSTANTIATE_TEST_SUITE_P(Bitness, MfM7InventoryTypes, ::testing::Values(false, true),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

class MfM7InventoryB : public MfM7InventoryMore {
protected:
    std::vector<std::string> b_rows(const char* section, const std::string& prefix) {
        std::vector<std::string> out;
        for (const auto& l : Recording::load("mf_m7_inventory_b_probe", is64 ? 64 : 32).section(section))
            if (l.rfind(prefix, 0) == 0) out.push_back(l);
        return out;
    }
    GuestAddr coll() {
        const GuestAddr o = out_ptr();
        EXPECT_EQ(mgr.collections().create(marshaler, o), 0u);
        return static_cast<GuestAddr>(rd_ptr(o));
    }
    void add(GuestAddr c, GuestAddr e) { EXPECT_EQ(hr(MfIface::Collection, c, 5, {e}), 0u); }
    GuestAddr attrs_with(u32 v) {
        const GuestAddr o = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::Attributes, o), 0u);
        const GuestAddr a = static_cast<GuestAddr>(rd_ptr(o));
        mgr.table().find_as<MfAttributeObject>(a)->attrs.set_u32(marshaler, kProbeKey, v);
        return a;
    }
    GuestAddr type_of(const MfGuid& major, const MfGuid& sub) {
        const GuestAddr o = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::MediaType, o), 0u);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(o));
        auto& st = mgr.table().find_as<MfAttributeObject>(t)->attrs;
        st.set_guid(marshaler, mfguid::MF_MT_MAJOR_TYPE, major);
        st.set_guid(marshaler, mfguid::MF_MT_SUBTYPE, sub);
        return t;
    }
    GuestAddr sample_of(std::optional<i64> t, std::optional<i64> d, u32 len) {
        const GuestAddr so = out_ptr(), bo = out_ptr();
        EXPECT_EQ(mgr.samples().create(marshaler, so), 0u);
        const GuestAddr s = static_cast<GuestAddr>(rd_ptr(so));
        auto o = mgr.samples().find(s);
        if (len) {
            EXPECT_EQ(mgr.buffers().create_memory(marshaler, len, bo), 0u);
            const GuestAddr buf = static_cast<GuestAddr>(rd_ptr(bo));
            EXPECT_EQ(mgr.buffers().set_current_length_any(marshaler, buf, len), 0u);
            o->add_buffer(marshaler, buf);
            (void)mgr.table().release(marshaler, buf);
        }
        if (t) o->set_sample_time(*t);
        if (d) o->set_sample_duration(*d);
        return s;
    }
    std::string sample_facts(const std::string& tag, GuestAddr s) {
        auto o = mgr.samples().find(s);
        u32 total = 0;
        (void)o->total_length(marshaler, total);
        return rowf("%s: buffers=%zu length=%u time=%lld duration=%lld", tag.c_str(), o->buffers().size(), total,
                    (long long)o->sample_time().value_or(-1), (long long)o->sample_duration().value_or(-1));
    }
    /// The manager behind a mux object's item @p key, QueryInterface'd for @p iface.
    GuestAddr manager_of(GuestAddr obj, const MfGuid& key, MfIface iface) {
        auto item = mgr.table().find_as<MfAttributeObject>(obj)->attrs.get(key);
        if (!item || item->vt != kVtUnknown) return 0;
        const GuestAddr q = out_ptr();
        if (hr(iface, item->punk, 0, {put_guid(MfObjectTable::iid(iface)), q}) != 0) return 0;
        return static_cast<GuestAddr>(rd_ptr(q));
    }
    std::vector<u64> mask_args(u64 v) {
        if (is64) return {v};
        return {v & 0xFFFFFFFFu, v >> 32};
    }
    static std::string guid_text(const MfGuid& g) {
        return rowf("{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", g.data1, g.data2, g.data3, g.data4[0], g.data4[1],
                    g.data4[2], g.data4[3], g.data4[4], g.data4[5], g.data4[6], g.data4[7]);
    }
    static constexpr MfGuid kProbeKey = mf_guid(0x7a1b2c3d, 0x1111, 0x4222, 0x83, 0x33, 0x44, 0x44, 0x55, 0x55, 0x66, 0x66);
    static constexpr MfGuid kAttrKey = mf_guid(0x6ea542b0, 0x281f, 0x4231, 0xa4, 0x64, 0xfe, 0x2f, 0x50, 0x22, 0x50, 0x1c);
    static constexpr MfGuid kTypeKey = mf_guid(0x13c78fb5, 0xf275, 0x4ea0, 0xbb, 0x5f, 0x02, 0x49, 0x83, 0x2b, 0x0d, 0x6e);
    static constexpr MfGuid kSampleKey = mf_guid(0x8dcdee79, 0x6b5a, 0x4c45, 0x8d, 0xb9, 0x20, 0xb3, 0x95, 0xf0, 0x2f, 0xcf);
};

TEST_P(MfM7InventoryB, MuxManagersRowsReplay) {
    // mf_m7_inventory_b_probe "== M7 inventory B": the mux rows, in order.
    load_modules(true);
    std::vector<std::string> got;
    const char* ident_same = "same";
    auto ident = [&](GuestAddr a, GuestAddr b) { return a == b ? ident_same : (a ? "other" : "null"); };
    const GuestAddr ca = coll(), ct = coll(), cs = coll();
    const GuestAddr a1 = attrs_with(1), a2 = attrs_with(2);
    const GuestAddr t1 = type_of(mfguid::MFMediaType_Video, mfguid::MFVideoFormat_NV12);
    const GuestAddr t2 = type_of(mfguid::MFMediaType_Audio, mfguid::MFAudioFormat_PCM);
    const GuestAddr s1 = sample_of(0, 1000, 10), s2 = sample_of(500, 2000, 20);
    add(ca, a1); add(ca, a2); add(ct, t1); add(ct, t2); add(cs, s1); add(cs, s2);
    const GuestAddr o = out_ptr();
    got.push_back(rowf("mux attributes(two) create -> %08x", call32("mfplat.dll", "MFCreateMuxStreamAttributes", {ca, o})));
    const GuestAddr mux = static_cast<GuestAddr>(rd_ptr(o));
    {
        const GuestAddr u = out_ptr();
        auto& st = mgr.table().find_as<MfAttributeObject>(mux)->attrs;
        got.push_back(rowf("mux attributes GetUnknown(manager key, IUnknown) -> %08x", st.get(kAttrKey) ? 0u : 0xC00D36E6u));
        const GuestAddr m = manager_of(mux, kAttrKey, MfIface::MuxStreamAttributesManager);
        got.push_back(rowf("mux attributes GetUnknown(manager key, IMFMuxStreamAttributesManager) -> %08x", m ? 0u : 0x80004002u));
        ASSERT_NE(m, 0u);
        const u32 q1 = hr(MfIface::MuxStreamAttributesManager, m, 0, {put_guid(mft::IID_IMFAttributes), u});
        const u32 q2 = hr(MfIface::MuxStreamAttributesManager, m, 0,
                          {put_guid(MfObjectTable::iid(MfIface::MuxStreamMediaTypeManager)), u});
        const u32 q3 = hr(MfIface::MuxStreamAttributesManager, m, 0, {put_guid(MfObjectTable::iid(MfIface::Collection)), u});
        got.push_back(rowf("mux attributes manager QI: IMFAttributes=%08x IMFMuxStreamMediaTypeManager=%08x IMFCollection=%08x", q1, q2, q3));
        const GuestAddr n = alloc(4);
        got.push_back(rowf("mux attributes GetStreamCount -> %08x", hr(MfIface::MuxStreamAttributesManager, m, 3, {n})));
        got.push_back(rowf("mux attributes stream count=%u", rd32(n)));
        const GuestAddr g = out_ptr();
        u32 h = hr(MfIface::MuxStreamAttributesManager, m, 4, {0, g});
        got.push_back(rowf("mux attributes GetAttributes(0) -> %08x %s", h, ident(static_cast<GuestAddr>(rd_ptr(g)), a1)));
        got.push_back(rowf("mux attributes GetAttributes(0) value=%u",
                           mgr.table().find_as<MfAttributeObject>(static_cast<GuestAddr>(rd_ptr(g)))->attrs.get_u32(kProbeKey).value_or(0)));
        (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(g)));
        h = hr(MfIface::MuxStreamAttributesManager, m, 4, {1, g});
        got.push_back(rowf("mux attributes GetAttributes(1) -> %08x %s", h, ident(static_cast<GuestAddr>(rd_ptr(g)), a2)));
        (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(g)));
        ASSERT_TRUE(marshaler.write_ptr(g, 0xCCCCCCCCu).is_ok());
        h = hr(MfIface::MuxStreamAttributesManager, m, 4, {2, g});
        got.push_back(rowf("mux attributes GetAttributes(2) -> %08x out=%s", h,
                           rd_ptr(g) == 0xCCCCCCCCu ? "unchanged" : (rd_ptr(g) ? "set" : "null")));
        got.push_back(rowf("mux attributes GetAttributes(0, NULL) -> %08x", hr(MfIface::MuxStreamAttributesManager, m, 4, {0, 0})));
        got.push_back(rowf("mux attributes GetStreamCount(NULL) -> %08x", hr(MfIface::MuxStreamAttributesManager, m, 3, {0})));
        mgr.table().find_as<MfAttributeObject>(a1)->attrs.set_u32(marshaler, kProbeKey, 5);
        (void)hr(MfIface::MuxStreamAttributesManager, m, 4, {0, g});
        got.push_back(rowf("mux attributes after the source changed: value=%u",
                           mgr.table().find_as<MfAttributeObject>(static_cast<GuestAddr>(rd_ptr(g)))->attrs.get_u32(kProbeKey).value_or(0)));
        (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(g)));
        EXPECT_EQ(hr(MfIface::Collection, ca, 8, {}), 0u);  // RemoveAllElements
        (void)hr(MfIface::MuxStreamAttributesManager, m, 3, {n});
        got.push_back(rowf("mux attributes count after the collection was emptied=%u", rd32(n)));
        (void)mgr.table().release(marshaler, m);
        (void)mgr.table().release(marshaler, mux);
    }
    got.push_back(rowf("mux type(two) create -> %08x", call32("mfplat.dll", "MFCreateMuxStreamMediaType", {ct, o})));
    const GuestAddr muxt = static_cast<GuestAddr>(rd_ptr(o));
    {
        const MfGuid mj = mgr.table().find_as<MfAttributeObject>(muxt)->attrs.get_guid(mfguid::MF_MT_MAJOR_TYPE).value_or(MfGuid{});
        got.push_back(rowf("mux type major=%s is MFMediaType_MultiplexedFrames=%d", guid_text(mj).c_str(), mj == kAttrKey ? 1 : 0));
        const GuestAddr m = manager_of(muxt, kTypeKey, MfIface::MuxStreamMediaTypeManager);
        got.push_back(rowf("mux type GetUnknown(manager key, IMFMuxStreamMediaTypeManager) -> %08x", m ? 0u : 0x80004002u));
        ASSERT_NE(m, 0u);
        const MfIface I = MfIface::MuxStreamMediaTypeManager;
        const GuestAddr n = alloc(4), g = out_ptr(), mk = alloc(8);
        got.push_back(rowf("mux type GetStreamCount -> %08x", hr(I, m, 3, {n})));
        got.push_back(rowf("mux type stream count=%u", rd32(n)));
        for (u32 i = 0; i < 2; ++i) {
            const u32 h = hr(I, m, 4, {i, g});
            got.push_back(rowf("mux type GetMediaType(%u) -> %08x %s", i, h, ident(static_cast<GuestAddr>(rd_ptr(g)), i ? t2 : t1)));
            (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(g)));
        }
        {
            const u32 h = hr(I, m, 4, {2, g});
            got.push_back(rowf("mux type GetMediaType(2) -> %08x out=%s", h, rd_ptr(g) ? "set" : "null"));
        }
        got.push_back(rowf("mux type GetMediaType(0, NULL) -> %08x", hr(I, m, 4, {0, 0})));
        put32(n, 99);
        got.push_back(rowf("mux type GetStreamConfigurationCount -> %08x", hr(I, m, 5, {n})));
        got.push_back(rowf("mux type configurations=%u", rd32(n)));
        for (u64 v : {u64{0x1}, u64{0x3}, u64{0x3}, u64{0x2}, u64{0x4}, u64{0x0}, u64{0x7}, ~u64{0}}) {
            std::vector<u64> args = mask_args(v);
            const u32 h = hr(I, m, 6, args);
            (void)hr(I, m, 5, {n});
            got.push_back(rowf("mux type AddStreamConfiguration(0x%llx) -> %08x configurations=%u", (unsigned long long)v, h, rd32(n)));
        }
        auto get_cfg = [&](const char* pre, u32 k) {
            ASSERT_TRUE(marshaler.write_u64(mk, 0xAAAA).is_ok());
            const u32 h = hr(I, m, 8, {k, mk});
            got.push_back(rowf("%sGetStreamConfiguration(%u) -> %08x 0x%llx", pre, k, h,
                               (unsigned long long)memory.read_u64(mk).value_or(0)));
        };
        for (u32 k = 0; k < 6; ++k) get_cfg("mux type ", k);
        got.push_back(rowf("mux type GetStreamConfiguration(0, NULL) -> %08x", hr(I, m, 8, {0, 0})));
        got.push_back(rowf("mux type GetStreamConfigurationCount(NULL) -> %08x", hr(I, m, 5, {0})));
        for (u64 v : {u64{0x3}, u64{0x3}, u64{0x8}, u64{0x0}}) {
            const u32 h = hr(I, m, 7, mask_args(v));
            (void)hr(I, m, 5, {n});
            got.push_back(rowf("mux type RemoveStreamConfiguration(0x%llx) -> %08x configurations=%u", (unsigned long long)v, h, rd32(n)));
        }
        for (u32 k = 0; k < 4; ++k) get_cfg("mux type after removes ", k);
        (void)mgr.table().release(marshaler, m);
        (void)mgr.table().release(marshaler, muxt);
    }
    got.push_back(rowf("mux sample(two) create -> %08x", call32("mfplat.dll", "MFCreateMuxStreamSample", {cs, o})));
    const GuestAddr muxs = static_cast<GuestAddr>(rd_ptr(o));
    {
        got.push_back(sample_facts("mux sample(two)", muxs));
        auto& st = mgr.samples().find(muxs)->attrs;
        got.push_back(rowf("mux sample(two) attributes count -> 00000000 %zu", st.count()));
        got.push_back(rowf("mux sample(two) attributes %s -> 00000000 unknown", guid_text(st.items().front().key).c_str()));
        const GuestAddr m = manager_of(muxs, kSampleKey, MfIface::MuxStreamSampleManager);
        got.push_back(rowf("mux sample GetUnknown(item 0, IMFMuxStreamSampleManager) -> %08x", m ? 0u : 0x80004002u));
        ASSERT_NE(m, 0u);
        const MfIface I = MfIface::MuxStreamSampleManager;
        const GuestAddr n = alloc(4), g = out_ptr();
        got.push_back(rowf("mux sample GetStreamCount -> %08x", hr(I, m, 3, {n})));
        got.push_back(rowf("mux sample stream count=%u", rd32(n)));
        for (u32 i = 0; i < 2; ++i) {
            const u32 h = hr(I, m, 4, {i, g});
            got.push_back(rowf("mux sample GetSample(%u) -> %08x %s", i, h, ident(static_cast<GuestAddr>(rd_ptr(g)), i ? s2 : s1)));
            (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(g)));
        }
        {
            const u32 h = hr(I, m, 4, {2, g});
            got.push_back(rowf("mux sample GetSample(2) -> %08x out=%s", h, rd_ptr(g) ? "set" : "null"));
        }
        got.push_back(rowf("mux sample GetSample(0, NULL) -> %08x", hr(I, m, 4, {0, 0})));
        const u64 lo = mgr.runtime().call(marshaler, m, 5, std::vector<u64>{m}.data(), 1);
        const u64 cfg = is64 ? lo : ((lo & 0xFFFFFFFFu) | ((cpu.gpr.rdx & 0xFFFFFFFFu) << 32));
        got.push_back(rowf("mux sample GetStreamConfiguration=0x%llx", (unsigned long long)cfg));
        (void)mgr.table().release(marshaler, m);
        (void)mgr.table().release(marshaler, muxs);
    }
    {
        const GuestAddr bad = coll(), odd = coll();
        add(bad, odd);
        got.push_back(rowf("mux attributes(non-attributes element) -> %08x", call32("mfplat.dll", "MFCreateMuxStreamAttributes", {bad, o})));
        got.push_back(rowf("mux type(non-type element) -> %08x", call32("mfplat.dll", "MFCreateMuxStreamMediaType", {bad, o})));
        got.push_back(rowf("mux sample(non-sample element) -> %08x", call32("mfplat.dll", "MFCreateMuxStreamSample", {bad, o})));
        EXPECT_EQ(hr(MfIface::Collection, bad, 8, {}), 0u);
        add(bad, 0);
        got.push_back(rowf("mux attributes(NULL element) -> %08x", call32("mfplat.dll", "MFCreateMuxStreamAttributes", {bad, o})));
        for (GuestAddr x : {bad, odd}) (void)mgr.table().release(marshaler, x);
    }
    for (GuestAddr x : {ca, ct, cs, a1, a2, t1, t2, s1, s2}) (void)mgr.table().release(marshaler, x);
    EXPECT_EQ(got, b_rows("M7 inventory B", "mux "));
}

TEST_P(MfM7InventoryB, MuxSampleTimesReplay) {
    // "== M7 inventory B2": the smallest time of the samples that have one,
    // the largest duration (0 when none), one 8-byte buffer, flags 0.
    load_modules(true);
    std::vector<std::string> got;
    auto rows = [&](const std::string& tag, GuestAddr c) {
        const GuestAddr o = out_ptr();
        got.push_back(rowf("%s create -> %08x", tag.c_str(), call32("mfplat.dll", "MFCreateMuxStreamSample", {c, o})));
        const GuestAddr x = static_cast<GuestAddr>(rd_ptr(o));
        ASSERT_NE(x, 0u);
        got.push_back(sample_facts(tag, x));
        auto so = mgr.samples().find(x);
        got.push_back(rowf("%s flags=0x%x", tag.c_str(), so->sample_flags()));
        auto b = mgr.buffers().find(so->buffers().front());
        got.push_back(rowf("%s buffer max=%u current=%u bytes: <uninitialized memory, not recorded>", tag.c_str(), b->max_length(),
                           b->current_length()));
        got.push_back(rowf("%s buffer QI IMF2DBuffer -> %08x", tag.c_str(),
                           hr(MfIface::MediaBuffer, so->buffers().front(), 0, {put_guid(MfObjectTable::iid(MfIface::Buffer2D)), out_ptr()})));
        const GuestAddr m = manager_of(x, kSampleKey, MfIface::MuxStreamSampleManager);
        const GuestAddr n = alloc(4);
        (void)hr(MfIface::MuxStreamSampleManager, m, 3, {n});
        const u64 lo = mgr.runtime().call(marshaler, m, 5, std::vector<u64>{m}.data(), 1);
        const u64 cfg = is64 ? lo : ((lo & 0xFFFFFFFFu) | ((cpu.gpr.rdx & 0xFFFFFFFFu) << 32));
        got.push_back(rowf("%s manager count=%u configuration=0x%llx", tag.c_str(), rd32(n), (unsigned long long)cfg));
        (void)mgr.table().release(marshaler, m);
        (void)mgr.table().release(marshaler, x);
    };
    const GuestAddr c = coll();
    const GuestAddr a = sample_of(500, 3000, 10), b = sample_of(100, 1000, 20), d = sample_of(7000, 50, 30);
    rows("mux sample empty", c);
    add(c, a);
    rows("mux sample one(500,3000)", c);
    add(c, b);
    rows("mux sample (500,3000)(100,1000)", c);
    add(c, d);
    rows("mux sample (500,3000)(100,1000)(7000,50)", c);
    EXPECT_EQ(hr(MfIface::Collection, c, 8, {}), 0u);
    const GuestAddr none = sample_of(std::nullopt, std::nullopt, 0);
    add(c, none);
    rows("mux sample no time", c);
    mgr.samples().find(none)->set_sample_time(42);
    rows("mux sample time only 42", c);
    std::vector<std::string> want = b_rows("M7 inventory B2", "mux sample ");
    EXPECT_EQ(got, want);
    // The empty collection's attributes and type ("count=0", configurations).
    EXPECT_EQ(hr(MfIface::Collection, c, 8, {}), 0u);
    const GuestAddr o = out_ptr();
    ASSERT_EQ(call32("mfplat.dll", "MFCreateMuxStreamAttributes", {c, o}), 0u);
    {
        const GuestAddr x = static_cast<GuestAddr>(rd_ptr(o));
        const GuestAddr m = manager_of(x, kAttrKey, MfIface::MuxStreamAttributesManager);
        const GuestAddr n = alloc(4);
        (void)hr(MfIface::MuxStreamAttributesManager, m, 3, {n});
        EXPECT_EQ(rowf("mux attributes empty -> 00000000 count=%u", rd32(n)), b_rows("M7 inventory B2", "mux attributes empty").at(0));
        (void)mgr.table().release(marshaler, m);
        (void)mgr.table().release(marshaler, x);
    }
    ASSERT_EQ(call32("mfplat.dll", "MFCreateMuxStreamMediaType", {c, o}), 0u);
    {
        const GuestAddr x = static_cast<GuestAddr>(rd_ptr(o));
        const GuestAddr m = manager_of(x, kTypeKey, MfIface::MuxStreamMediaTypeManager);
        const GuestAddr n = alloc(4), cc = alloc(4);
        (void)hr(MfIface::MuxStreamMediaTypeManager, m, 3, {n});
        (void)hr(MfIface::MuxStreamMediaTypeManager, m, 5, {cc});
        const u32 h0 = hr(MfIface::MuxStreamMediaTypeManager, m, 6, mask_args(0));
        const u32 h1 = hr(MfIface::MuxStreamMediaTypeManager, m, 6, mask_args(1));
        const auto w = b_rows("M7 inventory B2", "mux type empty");
        ASSERT_EQ(w.size(), 2u);
        EXPECT_EQ(rowf("mux type empty AddStreamConfiguration(0) -> %08x AddStreamConfiguration(1) -> %08x", h0, h1), w[0]);
        EXPECT_EQ(rowf("mux type empty -> 00000000 count=%u configurations=%u", rd32(n), rd32(cc)), w[1]);
        (void)mgr.table().release(marshaler, m);
        (void)mgr.table().release(marshaler, x);
    }
    for (GuestAddr x : {c, a, b, d, none}) (void)mgr.table().release(marshaler, x);
}

TEST_P(MfM7InventoryB, ExtensionActivatePersistRowsReplay) {
    // mf_m7_inventory_b_probe "ext activate ..." and mf_m7_probe's
    // MFCreateMediaExtensionActivate rows. ActivateObject runs
    // RoActivateInstance; without a Windows Runtime class behind the id it
    // is REGDB_E_CLASSNOTREG as on Windows ("ActivateObject -> 80040154").
    load_modules(true);
    const auto want = b_rows("M7 inventory B", "ext activate ");
    std::vector<std::string> got;
    const GuestAddr o = out_ptr();
    const GuestAddr cls = put_wstr(u"Windows.Media.Nonexistent");
    got.push_back(rowf("ext activate create -> %08x",
                       call32("mfplat.dll", "MFCreateMediaExtensionActivate", {cls, 0, put_guid(MfObjectTable::iid(MfIface::Activate)), o})));
    const GuestAddr act = static_cast<GuestAddr>(rd_ptr(o));
    ASSERT_NE(act, 0u);
    mgr.table().find_as<MfAttributeObject>(act)->attrs.set_u32(marshaler, kProbeKey, 7);
    const GuestAddr q = out_ptr();
    got.push_back(rowf("ext activate QI(IPersistStream) -> %08x",
                       hr(MfIface::Activate, act, 0, {put_guid(MfObjectTable::iid(MfIface::PersistStream)), q})));
    const GuestAddr ps = static_cast<GuestAddr>(rd_ptr(q));
    ASSERT_NE(ps, 0u);
    const GuestAddr c = alloc(16);
    const u32 hc = hr(MfIface::PersistStream, ps, 3, {c});
    MfGuid g{};
    (void)MfAttributeStore::read_guid(marshaler, c, g);
    got.push_back(rowf("ext activate GetClassID -> %08x %s", hc, guid_text(g).c_str()));
    got.push_back(rowf("ext activate IsDirty -> %08x", hr(MfIface::PersistStream, ps, 4, {})));
    const GuestAddr mx = alloc(8);
    ASSERT_TRUE(marshaler.write_u64(mx, 0x55).is_ok());
    const u32 hm = hr(MfIface::PersistStream, ps, 7, {mx});
    got.push_back(rowf("ext activate GetSizeMax -> %08x %llu", hm, (unsigned long long)memory.read_u64(mx).value_or(1)));
    auto mem = std::make_shared<Mem>();
    const GuestAddr st = mem_stream(mem);
    got.push_back(rowf("ext activate Save -> %08x", hr(MfIface::PersistStream, ps, 6, {st, 1})));
    // The attribute store lists its items by Data1 (MFT_PROCESS_LOCAL, the
    // probe key, the class id): Windows' bytes exactly.
    got.push_back(hex("ext activate saved", mem->data));
    got.push_back(rowf("ext activate IsDirty after Save(TRUE) -> %08x", hr(MfIface::PersistStream, ps, 4, {})));
    const GuestAddr o2 = out_ptr();
    ASSERT_EQ(call32("mfplat.dll", "MFCreateMediaExtensionActivate",
                     {put_wstr(u"Other.Class"), 0, put_guid(MfObjectTable::iid(MfIface::Activate)), o2}),
              0u);
    const GuestAddr other = static_cast<GuestAddr>(rd_ptr(o2));
    const GuestAddr q2 = out_ptr();
    ASSERT_EQ(hr(MfIface::Activate, other, 0, {put_guid(MfObjectTable::iid(MfIface::PersistStream)), q2}), 0u);
    const GuestAddr pb = static_cast<GuestAddr>(rd_ptr(q2));
    mem->pos = 0;
    got.push_back(rowf("ext activate Load into another -> %08x", hr(MfIface::PersistStream, pb, 5, {st})));
    {
        auto& as = mgr.table().find_as<MfAttributeObject>(other)->attrs;
        const auto v = as.get_u32(kProbeKey);
        got.push_back(rowf("ext activate after Load: count=%zu probe key -> %08x %u", as.count(), v ? 0u : 0xC00D36E6u, v.value_or(0)));
        auto s = as.get(mf_guid(0xde106d30, 0x42fb, 0x4767, 0x80, 0x8d, 0x0f, 0xcc, 0x68, 0x11, 0xb0, 0xb9));
        std::string utf8;
        for (char16_t ch : s ? s->str : std::u16string{}) utf8.push_back(static_cast<char>(ch));
        got.push_back(rowf("ext activate after Load: class string -> %08x %s", s ? 0u : 0xC00D36E6u, utf8.c_str()));
    }
    mem->data.clear();
    mem->pos = 0;
    got.push_back(rowf("ext activate Load from an empty stream -> %08x", hr(MfIface::PersistStream, pb, 5, {st})));
    EXPECT_EQ(got, want);
    // Recorded with mf_m7_probe: NULL class id, a riid it does not answer,
    // two attributes, ActivateObject of an unknown class.
    EXPECT_EQ(rowf("MFCreateMediaExtensionActivate(NULL) -> %08x",
                   call32("mfplat.dll", "MFCreateMediaExtensionActivate", {0, 0, put_guid(MfObjectTable::iid(MfIface::Activate)), o})),
              recorded("MFCreateMediaExtensionActivate(NULL) -> "));
    ASSERT_TRUE(marshaler.write_ptr(o, 0xCCCCCCCCu).is_ok());
    const u32 ht = call32("mfplat.dll", "MFCreateMediaExtensionActivate", {cls, 0, put_guid(MfObjectTable::iid(MfIface::Transform)), o});
    EXPECT_EQ(rowf("MFCreateMediaExtensionActivate(Windows.Media.Nonexistent, IMFTransform) -> %08x out=%s", ht,
                   rd_ptr(o) == 0xCCCCCCCCu ? "unchanged" : (rd_ptr(o) ? "set" : "null")),
              recorded("MFCreateMediaExtensionActivate(Windows.Media.Nonexistent, IMFTransform) -> "));
    const GuestAddr ao = out_ptr();
    ASSERT_EQ(call32("mfplat.dll", "MFCreateMediaExtensionActivate", {cls, 0, put_guid(MfObjectTable::iid(MfIface::Activate)), ao}), 0u);
    const GuestAddr fresh = static_cast<GuestAddr>(rd_ptr(ao));
    EXPECT_EQ(rowf("extension activate attribute count -> 00000000 %zu", mgr.table().find_as<MfAttributeObject>(fresh)->attrs.count()),
              recorded("extension activate attribute count -> "));
    const GuestAddr ob = out_ptr();
    const u32 ha = hr(MfIface::Activate, fresh, 33, {put_guid(mft::IID_IMFAttributes), ob});
    EXPECT_EQ(rowf("extension activate ActivateObject -> %08x %s", ha, rd_ptr(ob) ? "set" : "null"),
              recorded("extension activate ActivateObject -> "));
    EXPECT_EQ(hr(MfIface::Activate, fresh, 34, {}), 0u);  // ShutdownObject
    EXPECT_EQ(hr(MfIface::Activate, fresh, 35, {}), 0u);  // DetachObject
    for (GuestAddr x : {fresh, pb, other, ps, act}) (void)mgr.table().release(marshaler, x);
}

TEST_P(MfM7InventoryB, CrossAdapterRowsReplay) {
    // mf_m7_inventory_b_probe "cross ..." (winoracle-gpu): a D3D11 texture
    // (anything that is not an ID3D12Resource) E_POINTER, a subresource
    // other than 0 E_INVALIDARG; mf_m7_more_probe's NULL / non-texture rows.
    load_modules(true);
    const GuestAddr not12 = attrs_with(1);  // answers no ID3D12Resource, as a D3D11 texture does not
    const GuestAddr o = out_ptr();
    auto cross = [&](const MfGuid& riid, GuestAddr punk, u32 sub, u32 bu) {
        EXPECT_TRUE(marshaler.write_ptr(o, 0xCCCCCCCCu).is_ok());
        const u32 h = call32("mfplat.dll", "MFCreateDXGICrossAdapterBuffer", {put_guid(riid), punk, sub, bu, o});
        EXPECT_EQ(rd_ptr(o), 0u);
        return h;
    };
    std::vector<std::string> got, want;
    for (const auto& l : b_rows("M7 inventory B", "cross ")) {
        // "cross <name> sub=<s> bottomup=<b> create -> hr", "cross <name> sub=9 -> hr",
        // "cross <name> riid=IUnknown -> hr".
        if (l.find("CreateTexture2D") != std::string::npos) continue;
        want.push_back(l);
        const auto arrow = l.find(" -> ");
        const std::string head = l.substr(0, arrow);
        u32 h = 0;
        if (head.find(" riid=IUnknown") != std::string::npos) {
            h = cross(MfObjectTable::iid(MfIface::Unknown), not12, 0, 0);
        } else {
            const auto sp = head.find(" sub=");
            const u32 sub = static_cast<u32>(std::stoul(head.substr(sp + 5)));
            const auto bp = head.find(" bottomup=");
            const u32 bu = bp == std::string::npos ? 0 : static_cast<u32>(std::stoul(head.substr(bp + 10)));
            h = cross(mf_guid(0x6f15aaf2, 0xd208, 0x4e89, 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c), not12, sub, bu);
        }
        got.push_back(rowf("%s -> %08x", head.c_str(), h));
    }
    ASSERT_FALSE(want.empty());
    EXPECT_EQ(got, want);
    EXPECT_EQ(rowf("MFCreateDXGICrossAdapterBuffer(ID3D11Texture2D, NULL) -> %08x",
                   cross(mf_guid(0x6f15aaf2, 0xd208, 0x4e89, 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c), 0, 0, 0)),
              more_row("MFCreateDXGICrossAdapterBuffer(ID3D11Texture2D, NULL) -> "));
    EXPECT_EQ(rowf("MFCreateDXGICrossAdapterBuffer(IMFAttributes, a non-texture) -> %08x null",
                   cross(mft::IID_IMFAttributes, not12, 0, 0)),
              more_row("MFCreateDXGICrossAdapterBuffer(IMFAttributes, a non-texture) -> "));
    (void)mgr.table().release(marshaler, not12);
}

class MfM7InventoryC : public MfM7InventoryB {
protected:
    std::vector<std::string> c_rows(const std::string& prefix) {
        std::vector<std::string> out;
        for (const auto& l : Recording::load("mf_m7_inventory_c_probe", is64 ? 64 : 32).section("M7 inventory C"))
            if (l.rfind(prefix, 0) == 0) out.push_back(l);
        return out;
    }
    // The probe's keys (mf_m7_probe.c k_c_keys): ties on Data1, the high bit
    // of Data1 / Data2, and every later field.
    static constexpr MfGuid kKeys[10] = {
        mf_guid(0x90000000, 0x0001, 0x0001, 0, 0, 0, 0, 0, 0, 0, 1),
        mf_guid(0x7fffffff, 0x0001, 0x0001, 0, 0, 0, 0, 0, 0, 0, 1),
        mf_guid(0x10000000, 0x0002, 0x0001, 0, 0, 0, 0, 0, 0, 0, 1),
        mf_guid(0x10000000, 0x0001, 0x8000, 0, 0, 0, 0, 0, 0, 0, 1),
        mf_guid(0x10000000, 0x0001, 0x0001, 2, 0, 0, 0, 0, 0, 0, 0),
        mf_guid(0x10000000, 0x0001, 0x0001, 1, 0, 0, 0, 0, 0, 0, 0xff),
        mf_guid(0x10000000, 0x8000, 0x0001, 0, 0, 0, 0, 0, 0, 0, 1),
        mf_guid(0x00000001, 0x0001, 0x0001, 0, 0, 0, 0, 0, 0, 0, 1),
        mf_guid(0x10000000, 0x0001, 0x0002, 0, 0, 0, 0, 0, 0, 0, 1),
        mf_guid(0x10000000, 0x0001, 0x0001, 1, 0, 0, 0, 0, 0, 0, 0x01),
    };
    /// "<tag> order (n): k.." through GetCount (30) / GetItemByIndex (31).
    std::string order(const std::string& tag, MfIface iface, GuestAddr a) {
        const GuestAddr n = alloc(4);
        EXPECT_EQ(hr(iface, a, 30, {n}), 0u);
        std::string r = rowf("%s order (%u):", tag.c_str(), rd32(n));
        for (u32 i = 0; i < rd32(n); ++i) {
            const GuestAddr k = alloc(16), pv = alloc(24);
            fill(pv, 24, 0);
            if (hr(iface, a, 31, {i, k, pv}) != 0) { r += " fail"; continue; }
            MfGuid g{};
            (void)MfAttributeStore::read_guid(marshaler, k, g);
            int x = -1;
            for (int j = 0; j < 10; ++j)
                if (kKeys[j] == g) x = j;
            r += x >= 0 ? rowf(" k%d", x) : std::string(" other");
        }
        return r;
    }
    u32 set32(MfIface iface, GuestAddr a, int k, u32 v) { return hr(iface, a, 21, {put_guid(kKeys[k]), v}); }
    std::vector<u8> blob_of(const std::string& tag, GuestAddr a, std::vector<std::string>& got) {
        const GuestAddr sz = alloc(4);
        const u32 h = call32("mfplat.dll", "MFGetAttributesAsBlobSize", {a, sz});
        got.push_back(rowf("%s blob size -> %08x %u", tag.c_str(), h, rd32(sz)));
        const GuestAddr buf = alloc(rd32(sz));
        const u32 h2 = call32("mfplat.dll", "MFGetAttributesAsBlob", {a, buf, rd32(sz)});
        std::vector<u8> b = read_bytes(buf, rd32(sz));
        std::string r = rowf("%s blob -> %08x:", tag.c_str(), h2);
        for (u8 c : b) r += rowf(" %02x", c);
        got.push_back(r);
        return b;
    }
    GuestAddr new_attrs() {
        const GuestAddr o = out_ptr();
        EXPECT_EQ(call32("mfplat.dll", "MFCreateAttributes", {o, 1}), 0u);
        return static_cast<GuestAddr>(rd_ptr(o));
    }
};

// mf_m7_inventory_c_probe "attr ..." (winoracle-gpu, both ABIs): an
// attribute store keeps its items ordered by Data1 (unsigned), a new key
// going before the keys of equal or greater Data1; a value or type change
// keeps the position; CopyAllItems, MFInitAttributesFromBlob and
// MFDeserializeAttributesFromStream set the items one by one (so ties come
// out reversed); the blob and the stream are in that order.
TEST_P(MfM7InventoryC, AttributeOrderRowsReplay) {
    load_modules(true);
    const MfIface A = MfIface::Attributes;
    std::vector<std::string> want, got;
    for (const auto& l : c_rows(""))
        if (l.rfind("attr ", 0) == 0 || l.rfind("media type ", 0) == 0) want.push_back(l);
    const int ins[10] = {3, 0, 7, 5, 9, 1, 6, 2, 8, 4};
    const GuestAddr a = new_attrs();
    for (int k : ins) ASSERT_EQ(set32(A, a, k, static_cast<u32>(k)), 0u);
    got.push_back("attr insert order: k3 k0 k7 k5 k9 k1 k6 k2 k8 k4");
    got.push_back(order("attr store", A, a));
    const std::vector<u8> blob = blob_of("attr store", a, got);
    ASSERT_EQ(set32(A, a, 3, 33), 0u);
    got.push_back(order("attr after SetUINT32(k3) again", A, a));
    {
        std::vector<u64> args{put_guid(kKeys[5])};
        for (u64 v : mask_args(55)) args.push_back(v);
        ASSERT_EQ(hr(A, a, 22, args), 0u);
    }
    got.push_back(order("attr after SetUINT64(k5) type change", A, a));
    ASSERT_EQ(hr(A, a, 19, {put_guid(kKeys[0])}), 0u);
    got.push_back(order("attr after DeleteItem(k0)", A, a));
    ASSERT_EQ(set32(A, a, 0, 100), 0u);
    got.push_back(order("attr after SetUINT32(k0) re-add", A, a));
    const GuestAddr b = new_attrs();
    ASSERT_EQ(set32(A, b, 9, 999), 0u);
    ASSERT_EQ(hr(A, b, 21, {put_guid(mfguid::MF_MT_MAJOR_TYPE), 1}), 0u);
    got.push_back(rowf("attr CopyAllItems(a -> b with k9 and MF_MT_MAJOR_TYPE) -> %08x", hr(A, a, 32, {b})));
    got.push_back(order("attr copy target", A, b));
    std::vector<u8> cur;
    {
        const GuestAddr sz = alloc(4);
        ASSERT_EQ(call32("mfplat.dll", "MFGetAttributesAsBlobSize", {a, sz}), 0u);
        const GuestAddr buf = alloc(rd32(sz));
        ASSERT_EQ(call32("mfplat.dll", "MFGetAttributesAsBlob", {a, buf, rd32(sz)}), 0u);
        cur = read_bytes(buf, rd32(sz));
        const GuestAddr c = new_attrs();
        got.push_back(rowf("attr MFInitAttributesFromBlob -> %08x", call32("mfplat.dll", "MFInitAttributesFromBlob", {c, buf, rd32(sz)})));
        got.push_back(order("attr from blob", A, c));
    }
    {
        // Three u32 items written k8, k7, k0 after the store's own header.
        std::vector<u8> hb(8 + 3 * 32, 0);
        std::memcpy(hb.data(), cur.data(), 8);
        hb[4] = 3;
        hb[5] = hb[6] = hb[7] = 0;
        const int ks[3] = {8, 7, 0};
        for (int j = 0; j < 3; ++j) {
            u8* e = hb.data() + 8 + j * 32;
            std::memcpy(e, &kKeys[ks[j]], 16);
            e[16] = 0x13;  // MF_ATTRIBUTE_UINT32
            e[24] = static_cast<u8>(ks[j]);
        }
        got.push_back(rowf("attr hand blob header from store: %02x %02x %02x %02x %02x %02x %02x %02x", hb[0], hb[1], hb[2],
                           hb[3], hb[4], hb[5], hb[6], hb[7]));
        const GuestAddr h = new_attrs();
        got.push_back(rowf("attr MFInitAttributesFromBlob(hand k8 k7 k0) -> %08x",
                           call32("mfplat.dll", "MFInitAttributesFromBlob", {h, put_bytes(hb), static_cast<u64>(hb.size())})));
        got.push_back(order("attr from hand blob", A, h));
    }
    {
        const GuestAddr o = out_ptr();
        ASSERT_EQ(call32("mfplat.dll", "MFCreateMediaType", {o}), 0u);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(o));
        for (int k : ins) ASSERT_EQ(set32(MfIface::MediaType, t, k, static_cast<u32>(k)), 0u);
        got.push_back(order("media type", MfIface::MediaType, t));
    }
    {
        auto mem = std::make_shared<Mem>();
        const GuestAddr st = mem_stream(mem);
        got.push_back(rowf("attr MFSerializeAttributesToStream -> %08x", call32("mfplat.dll", "MFSerializeAttributesToStream", {a, 0, st})));
        got.push_back(hex("attr serialized", mem->data));
        mem->pos = 0;
        const GuestAddr r = new_attrs();
        got.push_back(rowf("attr MFDeserializeAttributesFromStream -> %08x",
                           call32("mfplat.dll", "MFDeserializeAttributesFromStream", {r, 0, st})));
        got.push_back(order("attr deserialized", A, r));
    }
    (void)blob;
    EXPECT_EQ(got, want);
}

INSTANTIATE_TEST_SUITE_P(Bitness, MfM7InventoryC, ::testing::Values(false, true),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

class MfM7ObjectBuffers : public MfM7InventoryC {
protected:
    static constexpr MfGuid kIidSurface9 = kIID_IDirect3DSurface9;
    static constexpr MfGuid kIidWicBitmap = mf_guid(0x00000121, 0xa8f2, 0x4877, 0xba, 0x0a, 0xfd, 0x2b, 0x66, 0x45, 0xfb, 0x94);
    static constexpr u32 kInvalidCall = 0x8876086cu;      // D3DERR_INVALIDCALL
    static constexpr u32 kAlreadyLocked = 0x88982f0du;    // WINCODEC_ERR_ALREADYLOCKED

    /// A guest surface (d3d9.h GetDesc 12, LockRect 13, UnlockRect 14) whose
    /// LockRect answers @p pitch, D3DERR_INVALIDCALL while locked or when not lockable.
    struct Surf {
        u32 format, w, h;
        i32 pitch;
        GuestAddr bits{0};
        bool locked{false};
        bool lockable{true};
    };
    GuestAddr make_surface(std::shared_ptr<Surf> s, bool is_surface = true) {
        const GuestAddr at = make_fake(is_surface ? std::vector<MfGuid>{kIidSurface9} : std::vector<MfGuid>{});
        s->bits = alloc(static_cast<usize>(s->pitch) * s->h * 2 + 64);
        fill(s->bits, static_cast<usize>(s->pitch) * s->h * 2 + 64, 0);
        FakeGuestObject& f = fake(at);
        f.slots[12] = [s](Marshaler& m, const u64* a, usize) {
            const GuestAddr d = static_cast<GuestAddr>(a[1]);
            (void)m.write_u32(d, s->format);
            (void)m.write_u32(d + 24, s->w);
            (void)m.write_u32(d + 28, s->h);
            return S_OK_HR;
        };
        f.slots[13] = [s](Marshaler& m, const u64* a, usize) {
            if (s->locked || !s->lockable) return kInvalidCall;
            const GuestAddr lr = static_cast<GuestAddr>(a[1]);
            (void)m.write_u32(lr, static_cast<u32>(s->pitch));
            (void)m.write_ptr(lr + (m.cpu_is_64bit() ? 8u : 4u), s->bits);
            s->locked = true;
            return S_OK_HR;
        };
        f.slots[14] = [s](Marshaler&, const u64*, usize) {
            if (!s->locked) return kInvalidCall;
            s->locked = false;
            return S_OK_HR;
        };
        return at;
    }
    /// A guest IWICBitmap (GetSize 3, GetPixelFormat 4, Lock 8) whose locks
    /// (IWICBitmapLock GetStride 4, GetDataPointer 5) answer @p stride; a
    /// write lock is exclusive (WINCODEC_ERR_ALREADYLOCKED).
    struct Wic {
        MfGuid format;
        u32 w, h, stride, bpp;
        GuestAddr bits{0};
        u32 readers{0};
        bool writer{false};
    };
    GuestAddr make_bitmap(std::shared_ptr<Wic> b) {
        const GuestAddr at = make_fake({kIidWicBitmap});
        b->bits = alloc(static_cast<usize>(b->stride) * b->h + 64);
        fill(b->bits, static_cast<usize>(b->stride) * b->h + 64, 0);
        FakeGuestObject& f = fake(at);
        f.slots[3] = [b](Marshaler& m, const u64* a, usize) {
            (void)m.write_u32(static_cast<GuestAddr>(a[1]), b->w);
            (void)m.write_u32(static_cast<GuestAddr>(a[2]), b->h);
            return S_OK_HR;
        };
        f.slots[4] = [b](Marshaler& m, const u64* a, usize) {
            return MfAttributeStore::write_guid(m, static_cast<GuestAddr>(a[1]), b->format) ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[8] = [this, b](Marshaler& m, const u64* a, usize) {
            const u32 flags = static_cast<u32>(a[2]);
            if (b->writer || ((flags & 2) && b->readers)) return kAlreadyLocked;
            const bool w = (flags & 2) != 0;
            if (w) b->writer = true; else ++b->readers;
            const GuestAddr lk = make_fake();
            auto refs = std::make_shared<u32>(1);
            FakeGuestObject& l = fake(lk);
            l.slots[4] = [b](Marshaler& mm, const u64* x, usize) {
                return mm.write_u32(static_cast<GuestAddr>(x[1]), b->stride).is_ok() ? S_OK_HR : E_POINTER_HR;
            };
            l.slots[5] = [b](Marshaler& mm, const u64* x, usize) {
                // WIC's lock size: stride * (rows - 1) + the last row's bytes.
                (void)mm.write_u32(static_cast<GuestAddr>(x[1]), b->stride * (b->h - 1) + b->w * b->bpp);
                (void)mm.write_ptr(static_cast<GuestAddr>(x[2]), b->bits);
                return S_OK_HR;
            };
            l.slots[1] = [refs](Marshaler&, const u64*, usize) { return ++*refs; };
            l.slots[2] = [refs, b, w](Marshaler&, const u64*, usize) {
                if (--*refs == 0) {
                    if (w) b->writer = false; else --b->readers;
                }
                return *refs;
            };
            return m.write_ptr(static_cast<GuestAddr>(a[3]), lk).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        return at;
    }
    u32 refs_of(GuestAddr o) { return fake_refs(o); }
    GuestAddr dx_create(GuestAddr surface, bool bu, u32& h, const MfGuid& riid = kIidSurface9) {
        const GuestAddr o = out_ptr();
        h = call32("mfplat.dll", "MFCreateDXSurfaceBuffer", {put_guid(riid), surface, bu ? 1u : 0u, o});
        return static_cast<GuestAddr>(rd_ptr(o));
    }
    GuestAddr wic_create(GuestAddr bmp, u32& h, const MfGuid& riid = kIidWicBitmap) {
        const GuestAddr o = out_ptr();
        h = call32("mfplat.dll", "MFCreateWICBitmapBuffer", {put_guid(riid), bmp, o});
        return static_cast<GuestAddr>(rd_ptr(o));
    }
    GuestAddr b2d(GuestAddr b) {
        auto [h, p] = qi(MfIface::MediaBuffer, b, mfdxgi_iid_2d2());
        return h == 0 ? p : 0;
    }
    static MfGuid mfdxgi_iid_2d2() { return MfObjectTable::iid(MfIface::Buffer2D2); }
    u8 byte_at(GuestAddr p) { return p ? read_bytes(p, 1)[0] : 0; }
    void put_byte(GuestAddr p, u8 v) { fill(p, 1, v); }

    // mf_m7_probe.c c_buffer_rows.
    std::string rows_c(const std::string& tag, GuestAddr b) {
        const GuestAddr mx = alloc(4);
        (void)hr(MfIface::MediaBuffer, b, 7, {mx});
        std::string r = rowf("%s max=%u", tag.c_str(), rd32(mx));
        if (const GuestAddr d = b2d(b)) {
            const GuestAddr cl = alloc(4), p = out_ptr(), pitch = alloc(4), s0 = alloc(8), start = alloc(8), len = alloc(4);
            fill(cl, 4, 0); fill(pitch, 4, 0); fill(s0, 8, 0); fill(start, 8, 0); fill(len, 4, 0);
            (void)hr(MfIface::Buffer2D2, d, 7, {cl});
            r += rowf(" contiguous=%u", rd32(cl));
            u32 h = hr(MfIface::Buffer2D2, d, 3, {p, pitch});
            r += rowf(" Lock2D=%08x pitch=%d", h, static_cast<i32>(rd32(pitch)));
            if (h == 0) (void)hr(MfIface::Buffer2D2, d, 4);
            h = hr(MfIface::Buffer2D2, d, 10, {1, s0, pitch, start, len});
            r += rowf(" Lock2DSize=%08x pitch=%d length=%u start=%s", h, static_cast<i32>(rd32(pitch)), rd32(len),
                      rd_ptr(s0) == rd_ptr(start) ? "scanline0" : "other");
            if (h == 0) (void)hr(MfIface::Buffer2D2, d, 4);
            (void)release(MfIface::Buffer2D2, d);
        }
        const GuestAddr q = alloc(8), m1 = alloc(4), c1 = alloc(4);
        fill(q, 8, 0); fill(m1, 4, 0); fill(c1, 4, 0);
        const u32 h = hr(MfIface::MediaBuffer, b, 3, {q, m1, c1});
        r += rowf(" Lock=%08x max=%u current=%u", h, rd32(m1), rd32(c1));
        if (h == 0) (void)hr(MfIface::MediaBuffer, b, 4);
        return r;
    }
    // mf_m7_probe.c b_buffer_rows (the rows before GetService).
    void rows_b(const std::string& tag, GuestAddr b, std::vector<std::string>& got) {
        const GuestAddr mx = alloc(4), cu = alloc(4);
        fill(mx, 4, 0); fill(cu, 4, 0);
        got.push_back(rowf("%s GetMaxLength -> %08x", tag.c_str(), hr(MfIface::MediaBuffer, b, 7, {mx})));
        got.push_back(rowf("%s GetCurrentLength -> %08x", tag.c_str(), hr(MfIface::MediaBuffer, b, 5, {cu})));
        got.push_back(rowf("%s lengths: max=%u current=%u", tag.c_str(), rd32(mx), rd32(cu)));
        auto q2 = qi(MfIface::MediaBuffer, b, MfObjectTable::iid(MfIface::Buffer2D));
        auto q22 = qi(MfIface::MediaBuffer, b, MfObjectTable::iid(MfIface::Buffer2D2));
        auto qdx = qi(MfIface::MediaBuffer, b, MfObjectTable::iid(MfIface::DxgiBuffer));
        auto qgs = qi(MfIface::MediaBuffer, b, kIID_IMFGetService);
        got.push_back(rowf("%s QI: IMF2DBuffer=%08x IMF2DBuffer2=%08x IMFDXGIBuffer=%08x IMFGetService=%08x", tag.c_str(),
                           q2.first, q22.first, qdx.first, qgs.first));
        if (q2.first == 0) {
            const GuestAddr d = q2.second, p = alloc(8), pitch = alloc(4), cont = alloc(4), cl = alloc(4);
            fill(p, 8, 0); fill(pitch, 4, 0); fill(cl, 4, 0);
            ASSERT_TRUE(memory.write_u32(cont, 0xFFFFFFFFu).is_ok());
            const u32 h = hr(MfIface::Buffer2D2, d, 3, {p, pitch});
            got.push_back(rowf("%s Lock2D -> %08x pitch=%d", tag.c_str(), h, static_cast<i32>(rd32(pitch))));
            if (h == 0) {
                put_byte(static_cast<GuestAddr>(rd_ptr(p)), 0x11);
                put_byte(static_cast<GuestAddr>(rd_ptr(p)) + 1, 0x22);
                got.push_back(rowf("%s Unlock2D -> %08x", tag.c_str(), hr(MfIface::Buffer2D2, d, 4)));
            }
            got.push_back(rowf("%s IsContiguousFormat -> %08x", tag.c_str(), hr(MfIface::Buffer2D2, d, 6, {cont})));
            got.push_back(rowf("%s contiguous=%d", tag.c_str(), static_cast<i32>(rd32(cont))));
            const u32 hc = hr(MfIface::Buffer2D2, d, 7, {cl});
            got.push_back(rowf("%s GetContiguousLength -> %08x %u", tag.c_str(), hc, rd32(cl)));
        }
        {
            const GuestAddr q = alloc(8), m1 = alloc(4), c1 = alloc(4);
            fill(q, 8, 0); fill(m1, 4, 0); fill(c1, 4, 0);
            const u32 h = hr(MfIface::MediaBuffer, b, 3, {q, m1, c1});
            const GuestAddr data = h == 0 ? static_cast<GuestAddr>(rd_ptr(q)) : 0;
            got.push_back(rowf("%s Lock -> %08x max=%u current=%u first=%02x%02x", tag.c_str(), h, rd32(m1), rd32(c1),
                               byte_at(data), data ? byte_at(data + 1) : 0));
            if (h == 0) got.push_back(rowf("%s Unlock -> %08x", tag.c_str(), hr(MfIface::MediaBuffer, b, 4)));
        }
        if (q22.first == 0) {
            const GuestAddr d = q22.second, s0 = alloc(8), pitch = alloc(4), start = alloc(8), len = alloc(4);
            fill(s0, 8, 0); fill(start, 8, 0); fill(pitch, 4, 0); fill(len, 4, 0);
            const u32 h = hr(MfIface::Buffer2D2, d, 10, {1, s0, pitch, start, len});
            got.push_back(rowf("%s Lock2DSize(Read) -> %08x pitch=%d length=%u start=%s", tag.c_str(), h,
                               static_cast<i32>(rd32(pitch)), rd32(len), rd_ptr(start) == rd_ptr(s0) ? "scanline0" : "other"));
            if (h == 0) (void)hr(MfIface::Buffer2D2, d, 4);
        }
        if (q2.first == 0) (void)release(MfIface::Buffer2D2, q2.second);
        if (q22.first == 0) (void)release(MfIface::Buffer2D2, q22.second);
        if (qdx.first == 0) (void)release(MfIface::DxgiBuffer, qdx.second);
        if (qgs.first == 0) (void)release(MfIface::GetService, qgs.second);
    }
    std::string service_row(const std::string& tag, GuestAddr b, GuestAddr object, const char* iname, const MfGuid& iid) {
        auto gs = qi(MfIface::MediaBuffer, b, kIID_IMFGetService);
        const GuestAddr o = out_ptr();
        const u32 h = hr(MfIface::GetService, gs.second, 3, {put_guid(mft::MR_BUFFER_SERVICE), put_guid(iid), o});
        const GuestAddr back = static_cast<GuestAddr>(rd_ptr(o));
        if (back) (void)mgr.runtime().release(marshaler, back);
        (void)release(MfIface::GetService, gs.second);
        return rowf("%s GetService(MR_BUFFER_SERVICE, %s) -> %08x %s", tag.c_str(), iname, h,
                    back == object ? "same" : (back ? "other" : "null"));
    }
    // mf_m7_probe.c c_buffer_edges.
    void edges(const std::string& t, GuestAddr b, std::vector<std::string>& got) {
        const char* tag = t.c_str();
        const MfIface MB = MfIface::MediaBuffer, D2 = MfIface::Buffer2D2;
        const GuestAddr mx = alloc(4), cu = alloc(4);
        (void)hr(MB, b, 7, {mx});
        const u32 max = rd32(mx);
        got.push_back(rowf("%s SetCurrentLength(max+1) -> %08x", tag, hr(MB, b, 6, {max + 1})));
        (void)hr(MB, b, 5, {cu});
        got.push_back(rowf("%s current after SetCurrentLength(max+1)=%u", tag, rd32(cu)));
        got.push_back(rowf("%s SetCurrentLength(5) -> %08x", tag, hr(MB, b, 6, {5})));
        (void)hr(MB, b, 5, {cu});
        got.push_back(rowf("%s current after SetCurrentLength(5)=%u", tag, rd32(cu)));
        const GuestAddr d = b2d(b);
        ASSERT_NE(d, 0u);
        const GuestAddr cl = alloc(4), p = alloc(8), pitch = alloc(4), p2 = alloc(8), pitch2 = alloc(4);
        fill(p, 8, 0); fill(p2, 8, 0);
        (void)hr(D2, d, 7, {cl});
        const u32 clen = rd32(cl);
        got.push_back(rowf("%s GetScanline0AndPitch unlocked -> %08x", tag, hr(D2, d, 5, {p, pitch})));
        u32 h = hr(D2, d, 3, {p, pitch});
        got.push_back(rowf("%s Lock2D -> %08x", tag, h));
        if (h == 0) {
            h = hr(D2, d, 5, {p2, pitch2});
            got.push_back(rowf("%s GetScanline0AndPitch locked -> %08x same=%d pitch=%d", tag, h, rd_ptr(p2) == rd_ptr(p),
                               static_cast<i32>(rd32(pitch2))));
            h = hr(D2, d, 3, {p2, pitch2});
            got.push_back(rowf("%s Lock2D nested -> %08x same=%d", tag, h, rd_ptr(p2) == rd_ptr(p)));
            if (h == 0) (void)hr(D2, d, 4);
            const GuestAddr q = alloc(8), m1 = alloc(4), c1 = alloc(4);
            h = hr(MB, b, 3, {q, m1, c1});
            got.push_back(rowf("%s Lock while Lock2D held -> %08x", tag, h));
            if (h == 0) (void)hr(MB, b, 4);
            put_byte(static_cast<GuestAddr>(rd_ptr(p)), 0x33);
            (void)hr(D2, d, 4);
        }
        got.push_back(rowf("%s Unlock2D unbalanced -> %08x", tag, hr(D2, d, 4)));
        {
            const GuestAddr q = alloc(8), q2 = alloc(8), m1 = alloc(4), c1 = alloc(4);
            fill(q, 8, 0); fill(q2, 8, 0);
            h = hr(MB, b, 3, {q, m1, c1});
            const GuestAddr qd = h == 0 ? static_cast<GuestAddr>(rd_ptr(q)) : 0;
            got.push_back(rowf("%s Lock -> %08x first=%02x", tag, h, byte_at(qd)));
            if (h == 0) {
                got.push_back(rowf("%s Lock2D while Lock held -> %08x", tag, hr(D2, d, 3, {q2, pitch2})));
                h = hr(MB, b, 3, {q2, m1, c1});
                got.push_back(rowf("%s Lock nested -> %08x same=%d", tag, h, rd_ptr(q2) == rd_ptr(q)));
                if (h == 0) (void)hr(MB, b, 4);
                put_byte(qd, 0x44);
                (void)hr(MB, b, 4);
            }
            got.push_back(rowf("%s Unlock unbalanced -> %08x", tag, hr(MB, b, 4)));
            fill(p, 8, 0);
            h = hr(D2, d, 3, {p, pitch});
            got.push_back(rowf("%s Lock2D after Lock write -> %08x first=%02x", tag, h,
                               h == 0 ? byte_at(static_cast<GuestAddr>(rd_ptr(p))) : 0));
            if (h == 0) (void)hr(D2, d, 4);
        }
        if (clen > 0 && clen < (1u << 20)) {
            const GuestAddr tmp = alloc(clen + 16);
            fill(tmp, clen + 16, 0x55);
            got.push_back(rowf("%s ContiguousCopyTo(short) -> %08x", tag, hr(D2, d, 8, {tmp, clen - 1})));
            h = hr(D2, d, 8, {tmp, clen + 16});
            got.push_back(rowf("%s ContiguousCopyTo(long) -> %08x first=%02x tail=%02x", tag, h, byte_at(tmp), byte_at(tmp + clen)));
            put_byte(tmp, 0x66);
            got.push_back(rowf("%s ContiguousCopyFrom(short) -> %08x", tag, hr(D2, d, 9, {tmp, clen - 1})));
            got.push_back(rowf("%s ContiguousCopyFrom -> %08x", tag, hr(D2, d, 9, {tmp, clen})));
            fill(p, 8, 0);
            h = hr(D2, d, 3, {p, pitch});
            got.push_back(rowf("%s Lock2D after ContiguousCopyFrom -> %08x first=%02x", tag, h,
                               h == 0 ? byte_at(static_cast<GuestAddr>(rd_ptr(p))) : 0));
            if (h == 0) (void)hr(D2, d, 4);
        }
        {
            const GuestAddr s0 = alloc(8), start = alloc(8), len = alloc(4);
            fill(s0, 8, 0); fill(len, 4, 0); fill(pitch, 4, 0);
            h = hr(D2, d, 10, {2, s0, pitch, start, len});
            got.push_back(rowf("%s Lock2DSize(Write) -> %08x pitch=%d length=%u first=%02x", tag, h, static_cast<i32>(rd32(pitch)),
                               rd32(len), h == 0 ? byte_at(static_cast<GuestAddr>(rd_ptr(s0))) : 0));
            if (h == 0) (void)hr(D2, d, 4);
            h = hr(D2, d, 10, {0, s0, pitch, start, len});
            got.push_back(rowf("%s Lock2DSize(0) -> %08x", tag, h));
            if (h == 0) (void)hr(D2, d, 4);
        }
        for (u32 side : {64u, 32u}) {
            const GuestAddr o = out_ptr();
            ASSERT_EQ(call32("mfplat.dll", "MFCreate2DMediaBuffer", {side, 32, 22, 0, o}), 0u);
            const GuestAddr dst = static_cast<GuestAddr>(rd_ptr(o));
            const GuestAddr dd = b2d(dst), dl = alloc(4);
            (void)hr(D2, dd, 7, {dl});
            h = hr(D2, d, 11, {dd});
            std::string r = rowf("%s Copy2DTo(2D RGB32 %ux32 contiguous=%u) -> %08x", tag, side, rd32(dl), h);
            if (side == 64) {
                const GuestAddr qp = alloc(8), qpitch = alloc(4);
                if (hr(D2, dd, 3, {qp, qpitch}) == 0) {
                    r += rowf(" first=%02x", byte_at(static_cast<GuestAddr>(rd_ptr(qp))));
                    (void)hr(D2, dd, 4);
                }
            }
            got.push_back(r);
            (void)release(D2, dd);
            (void)release(MB, dst);
        }
        (void)release(D2, d);
    }
    static u32 d3dfmt(const std::string& n) {
        static const std::map<std::string, u32> k = {
            {"A8R8G8B8", 21}, {"X8R8G8B8", 22}, {"R8G8B8", 20}, {"R5G6B5", 23}, {"X1R5G5B5", 24}, {"A1R5G5B5", 25},
            {"A4R4G4B4", 26}, {"A2R10G10B10", 35}, {"A2B10G10R10", 31}, {"A8B8G8R8", 32}, {"X8B8G8R8", 33},
            {"G16R16", 34}, {"A16B16G16R16", 36}, {"L8", 50}, {"A8L8", 51}, {"L16", 81}, {"A8", 28}, {"P8", 41},
            {"R32F", 114}, {"A32B32G32R32F", 116}, {"A16B16G16R16F", 113},
            {"YUY2", 0x32595559u}, {"UYVY", 0x59565955u}, {"NV12", 0x3231564Eu}, {"YV12", 0x32315659u},
            {"AYUV", 0x56555941u}, {"P010", 0x30313050u}};
        auto it = k.find(n);
        return it == k.end() ? 0 : it->second;
    }
    static const std::vector<std::pair<std::string, MfGuid>>& wic_formats() {
        // wincodec.h GUID_WICPixelFormat* (the probe's sweep).
        static const std::vector<std::pair<std::string, MfGuid>> k = {
        {"1bppIndexed", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x01)},
        {"2bppIndexed", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x02)},
        {"4bppIndexed", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x03)},
        {"8bppIndexed", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x04)},
        {"BlackWhite", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x05)},
        {"2bppGray", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x06)},
        {"4bppGray", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x07)},
        {"8bppGray", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x08)},
        {"8bppAlpha", mf_guid(0xe6cd0116,0xeeba,0x4161,0xaa,0x85,0x27,0xdd,0x9f,0xb3,0xa8,0x95)},
        {"16bppBGR555", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x09)},
        {"16bppBGR565", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x0a)},
        {"16bppBGRA5551", mf_guid(0x05ec7c2b,0xf1e6,0x4961,0xad,0x46,0xe1,0xcc,0x81,0x0a,0x87,0xd2)},
        {"16bppGray", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x0b)},
        {"24bppBGR", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x0c)},
        {"24bppRGB", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x0d)},
        {"32bppBGR", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x0e)},
        {"32bppBGRA", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x0f)},
        {"32bppPBGRA", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x10)},
        {"32bppRGB", mf_guid(0xd98c6b95,0x3efe,0x47d6,0xbb,0x25,0xeb,0x17,0x48,0xab,0x0c,0xf1)},
        {"32bppRGBA", mf_guid(0xf5c7ad2d,0x6a8d,0x43dd,0xa7,0xa8,0xa2,0x99,0x35,0x26,0x1a,0xe9)},
        {"32bppPRGBA", mf_guid(0x3cc4a650,0xa527,0x4d37,0xa9,0x16,0x31,0x42,0xc7,0xeb,0xed,0xba)},
        {"32bppGrayFloat", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x11)},
        {"48bppRGB", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x15)},
        {"48bppBGR", mf_guid(0xe605a384,0xb468,0x46ce,0xbb,0x2e,0x36,0xf1,0x80,0xe6,0x43,0x13)},
        {"64bppRGBA", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x16)},
        {"64bppBGRA", mf_guid(0x1562ff7c,0xd352,0x46f9,0x97,0x9e,0x42,0x97,0x6b,0x79,0x22,0x46)},
        {"64bppPRGBA", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x17)},
        {"96bppRGBFloat", mf_guid(0xe3fed78f,0xe8db,0x4acf,0x84,0xc1,0xe9,0x7f,0x61,0x36,0xb3,0x27)},
        {"128bppRGBAFloat", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x19)},
        {"32bppBGR101010", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x14)},
        {"32bppRGBA1010102", mf_guid(0x25238d72,0xfcf9,0x4522,0xb5,0x14,0x55,0x78,0xe5,0xad,0x55,0xe0)},
        {"16bppGrayHalf", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x3e)},
        {"64bppRGBAHalf", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x3a)},
        {"32bppCMYK", mf_guid(0x6fddc324,0x4e03,0x4bfe,0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x1c)},
        {"8bppY", mf_guid(0x91b4db54,0x2df9,0x42f0,0xb4,0x49,0x29,0x09,0xbb,0x3d,0xf8,0x8e)},
        {"16bppCbCr", mf_guid(0xff95ba6e,0x11e0,0x4263,0xbb,0x45,0x01,0x72,0x1f,0x34,0x60,0xa4)},
        };
        return k;
    }
};

// mf_m7_inventory_b_probe "dxsurface ..." and mf_m7_inventory_c_probe
// "c dxsurface ..." (winoracle-gpu, both ABIs): every recorded row of
// MFCreateDXSurfaceBuffer over a guest surface that answers LockRect with
// the recorded pitch.
TEST_P(MfM7ObjectBuffers, DXSurfaceRowsReplay) {
    load_modules(true);
    std::vector<std::string> want, got;
    // B: DEFAULT-pool surfaces (pitch 256).
    for (const char* spec : {"X8R8G8B8 64x32", "NV12 176x144", "YUY2 64x32"}) {
        const std::string name(spec);
        const std::string fmt = name.substr(0, name.find(' '));
        const u32 w = static_cast<u32>(std::stoul(name.substr(name.find(' ') + 1)));
        const u32 h = static_cast<u32>(std::stoul(name.substr(name.find('x') + 1)));
        for (const auto& l : b_rows("M7 inventory B", "dxsurface " + name + " ")) want.push_back(l);
        auto s = std::make_shared<Surf>(Surf{d3dfmt(fmt), w, h, 256});
        const GuestAddr surf = make_surface(s);
        for (int bu = 0; bu < 2; ++bu) {
            const std::string tag = rowf("dxsurface %s bottomup=%d", spec, bu);
            u32 hc = 0;
            const GuestAddr b = dx_create(surf, bu != 0, hc);
            got.push_back(rowf("%s create -> %08x", tag.c_str(), hc));
            if (b) {
                rows_b(tag, b, got);
                got.push_back(service_row(tag, b, surf, "IDirect3DSurface9", kIidSurface9));
                (void)release(MfIface::MediaBuffer, b);
            }
        }
        u32 hc = 0;
        (void)dx_create(surf, false, hc, MfObjectTable::iid(MfIface::Unknown));
        got.push_back(rowf("dxsurface %s riid=IUnknown -> %08x", spec, hc));
        EXPECT_EQ(refs_of(surf), 1u);
    }
    // C: the SYSTEMMEM sweep, at each format's recorded pitch.
    const auto c = c_rows("c dxsurface ");
    for (usize i = 0; i < c.size(); ++i) {
        const std::string& l = c[i];
        const auto pp = l.find(" surface pitch=");
        if (pp == std::string::npos || l.rfind("c dxsurface edges", 0) == 0) continue;
        const std::string head = l.substr(12, pp - 12);  // "<fmt> <w>x<h>"
        const std::string fmt = head.substr(0, head.find(' '));
        const u32 w = static_cast<u32>(std::stoul(head.substr(head.find(' ') + 1)));
        const u32 h = static_cast<u32>(std::stoul(head.substr(head.find('x') + 1)));
        const i32 pitch = std::stoi(l.substr(pp + 15));
        ASSERT_NE(d3dfmt(fmt), 0u) << fmt;
        want.push_back(l);
        got.push_back(l);
        for (const auto& r : c)
            if (r.rfind("c dxsurface " + head + " bottomup=", 0) == 0) want.push_back(r);
        auto s = std::make_shared<Surf>(Surf{d3dfmt(fmt), w, h, pitch});
        const GuestAddr surf = make_surface(s);
        for (int bu = 0; bu < 2; ++bu) {
            const std::string tag = rowf("c dxsurface %s bottomup=%d", head.c_str(), bu);
            u32 hc = 0;
            const GuestAddr b = dx_create(surf, bu != 0, hc);
            got.push_back(rowf("%s create -> %08x", tag.c_str(), hc));
            if (b) {
                got.push_back(rows_c(tag, b));
                (void)release(MfIface::MediaBuffer, b);
            }
        }
    }
    // Edge cases over a 64x32 X8R8G8B8 DEFAULT surface (pitch 256).
    for (const auto& l : c) {
        if (l.rfind("c dxsurface edges", 0) == 0 || l.rfind("c dxsurface create while", 0) == 0 ||
            l.rfind("c dxsurface while", 0) == 0 || l.rfind("c dxsurface render target", 0) == 0 ||
            l.rfind("c dxsurface a texture", 0) == 0 || l.rfind("c dxsurface texture level", 0) == 0)
            want.push_back(l);
    }
    {
        auto s = std::make_shared<Surf>(Surf{22, 64, 32, 256});
        const GuestAddr surf = make_surface(s);
        const u32 r0 = refs_of(surf);
        u32 hc = 0;
        GuestAddr b = dx_create(surf, false, hc);
        got.push_back(rowf("c dxsurface edges create -> %08x surface refs before=%u after=%u", hc, r0, refs_of(surf)));
        edges("c dxsurface edges", b, got);
        (void)release(MfIface::MediaBuffer, b);
        got.push_back(rowf("c dxsurface edges refs after buffer release=%u", refs_of(surf)));
        b = dx_create(surf, true, hc);
        edges("c dxsurface edges bottomup", b, got);
        (void)release(MfIface::MediaBuffer, b);
        s->locked = true;  // the app holds LockRect
        b = dx_create(surf, false, hc);
        got.push_back(rowf("c dxsurface create while app holds LockRect -> %08x", hc));
        got.push_back(rows_c("c dxsurface while app holds LockRect", b));
        (void)release(MfIface::MediaBuffer, b);
        s->locked = false;
    }
    {
        auto s = std::make_shared<Surf>(Surf{22, 64, 32, 256});
        s->lockable = false;
        const GuestAddr surf = make_surface(s);
        u32 hc = 0;
        const GuestAddr b = dx_create(surf, false, hc);
        got.push_back(rowf("c dxsurface render target (not lockable) create -> %08x", hc));
        got.push_back(rows_c("c dxsurface render target (not lockable)", b));
        (void)release(MfIface::MediaBuffer, b);
    }
    {
        auto t = std::make_shared<Surf>(Surf{21, 64, 32, 256});
        u32 hc = 0;
        GuestAddr b = dx_create(make_surface(t, false), false, hc);
        got.push_back(rowf("c dxsurface a texture (not a surface) -> %08x", hc));
        EXPECT_EQ(b, 0u);
        auto s = std::make_shared<Surf>(Surf{21, 32, 16, 128});
        b = dx_create(make_surface(s), false, hc);
        got.push_back(rowf("c dxsurface texture level 1 create -> %08x", hc));
        got.push_back(rows_c("c dxsurface texture level 1 (32x16)", b));
        (void)release(MfIface::MediaBuffer, b);
    }
    EXPECT_GT(want.size(), 200u);
    EXPECT_EQ(got, want);
    // mf_m7_probe "MFCreateDXSurfaceBuffer(IDirect3DSurface9, NULL): exception c0000005", "a non-surface -> 80004002 null".
    u32 hc = 0;
    (void)dx_create(0, false, hc);
    EXPECT_TRUE(pending_av());
    clear_pending();
    const GuestAddr none = dx_create(make_fake(), false, hc);
    EXPECT_EQ(rowf("MFCreateDXSurfaceBuffer(IDirect3DSurface9, a non-surface) -> %08x %s", hc, none ? "set" : "null"),
              recorded("MFCreateDXSurfaceBuffer(IDirect3DSurface9, a non-surface) -> "));
}

// mf_m7_inventory_b_probe "wic ..." and mf_m7_inventory_c_probe "c wic ...":
// MFCreateWICBitmapBuffer over a guest IWICBitmap at the recorded strides.
TEST_P(MfM7ObjectBuffers, WicBitmapRowsReplay) {
    load_modules(true);
    std::vector<std::string> want, got;
    auto guid_of = [](const std::string& n) {
        for (const auto& [k, g] : wic_formats())
            if (k == n) return g;
        ADD_FAILURE() << n;
        return MfGuid{};
    };
    // B: 32bppBGRA 64x32 (stride 256), 24bppBGR 30x10, 8bppGray 30x10.
    for (const auto& l : b_rows("M7 inventory B", "wic ")) want.push_back(l);
    for (const char* spec : {"32bppBGRA 64x32", "24bppBGR 30x10", "8bppGray 30x10"}) {
        const std::string name(spec);
        const std::string fmt = name.substr(0, name.find(' '));
        const u32 w = static_cast<u32>(std::stoul(name.substr(name.find(' ') + 1)));
        const u32 h = static_cast<u32>(std::stoul(name.substr(name.find('x') + 1)));
        const u32 bpp = fmt[0] == '3' ? 4 : fmt[0] == '2' ? 3 : 1;
        auto bm = std::make_shared<Wic>(Wic{guid_of(fmt), w, h, w == 64 ? 256u : (w * bpp + 3) & ~3u, bpp});
        const GuestAddr bmp = make_bitmap(bm);
        const std::string tag = rowf("wic %s", spec);
        u32 hc = 0;
        const GuestAddr b = wic_create(bmp, hc);
        got.push_back(rowf("%s create -> %08x", tag.c_str(), hc));
        if (b) {
            rows_b(tag, b, got);
            got.push_back(rowf("%s bitmap lock: stride=%u size=%u first=%02x%02x", tag.c_str(), bm->stride,
                               bm->stride * (h - 1) + w * bpp, byte_at(bm->bits), byte_at(bm->bits + 1)));
            got.push_back(service_row(tag, b, bmp, "IWICBitmap", kIidWicBitmap));
            (void)release(MfIface::MediaBuffer, b);
        }
        const GuestAddr b2 = wic_create(bmp, hc, MfObjectTable::iid(MfIface::Unknown));
        got.push_back(rowf("%s riid=IUnknown -> %08x", tag.c_str(), hc));
        if (b2) (void)release(MfIface::MediaBuffer, b2);
        EXPECT_EQ(refs_of(bmp), 1u);
    }
    // C: every WIC format at 30x10, at the recorded stride.
    const auto c = c_rows("c wic ");
    for (const auto& l : c) {
        const auto sp = l.find(" 30x10 bitmap stride=");
        if (sp == std::string::npos) continue;
        const std::string fmt = l.substr(6, sp - 6);
        const u32 stride = static_cast<u32>(std::stoul(l.substr(sp + 21)));
        const u32 size = static_cast<u32>(std::stoul(l.substr(l.find(" size=") + 6)));
        want.push_back(l);
        const std::string tag = rowf("c wic %s 30x10", fmt.c_str());
        for (const auto& r : c)
            if (r.rfind(tag + " create", 0) == 0 || r.rfind(tag + " max=", 0) == 0) want.push_back(r);
        // bpp only shapes the fake's lock size; the recorded size is reproduced from it.
        auto bm = std::make_shared<Wic>(Wic{guid_of(fmt), 30, 10, stride, 0});
        const GuestAddr bmp = make_bitmap(bm);
        got.push_back(rowf("%s bitmap stride=%u size=%u", tag.c_str(), stride, size));
        u32 hc = 0;
        const GuestAddr b = wic_create(bmp, hc);
        got.push_back(rowf("%s create -> %08x", tag.c_str(), hc));
        if (b) {
            got.push_back(rows_c(tag, b));
            (void)release(MfIface::MediaBuffer, b);
        }
    }
    for (const auto& l : c)
        if (l.rfind("c wic edges", 0) == 0 || l.rfind("c wic while", 0) == 0 || l.rfind("c wic from memory", 0) == 0)
            want.push_back(l);
    {
        auto bm = std::make_shared<Wic>(Wic{guid_of("32bppBGRA"), 64, 32, 256, 4});
        const GuestAddr bmp = make_bitmap(bm);
        const u32 r0 = refs_of(bmp);
        u32 hc = 0;
        const GuestAddr b = wic_create(bmp, hc);
        got.push_back(rowf("c wic edges create -> %08x bitmap refs before=%u after=%u", hc, r0, refs_of(bmp)));
        edges("c wic edges", b, got);
        bm->writer = true;  // the app holds a write lock
        got.push_back(rows_c("c wic while app holds a write lock", b));
        bm->writer = false;
        (void)release(MfIface::MediaBuffer, b);
        got.push_back(rowf("c wic edges refs after buffer release=%u", refs_of(bmp)));
    }
    {
        auto bm = std::make_shared<Wic>(Wic{guid_of("8bppGray"), 30, 10, 100, 1});
        u32 hc = 0;
        const GuestAddr b = wic_create(make_bitmap(bm), hc);
        got.push_back(rowf("c wic from memory stride 100 create -> %08x", hc));
        got.push_back(rows_c("c wic from memory stride 100", b));
        (void)release(MfIface::MediaBuffer, b);
    }
    EXPECT_EQ(want.size(), 144u);  // every "wic" (B) and "c wic" (C) row
    EXPECT_EQ(got, want);
    u32 hc = 0;
    (void)wic_create(0, hc);
    EXPECT_TRUE(pending_av());
    clear_pending();
    const GuestAddr none = wic_create(make_fake(), hc);
    EXPECT_EQ(rowf("MFCreateWICBitmapBuffer(IWICBitmap, a non-bitmap) -> %08x %s", hc, none ? "set" : "null"),
              recorded("MFCreateWICBitmapBuffer(IWICBitmap, a non-bitmap) -> "));
}

INSTANTIATE_TEST_SUITE_P(Bitness, MfM7ObjectBuffers, ::testing::Values(false, true),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

INSTANTIATE_TEST_SUITE_P(Bitness, MfM7InventoryB, ::testing::Values(false, true),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

INSTANTIATE_TEST_SUITE_P(Bitness, MfM7Inventory, ::testing::Values(false, true),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

}  // namespace
