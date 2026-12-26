// Persistent transform registrations on the capsule registry: MFTRegister,
// MFTUnregister, MFTGetInfo, and how a registry written by a guest installer
// is read back. Learn MFTRegister / MFTUnregister / MFTGetInfo, and
// mf_m2_registry_probe{64,32}.expected for the schema and every case Learn
// leaves open (cited per assertion).
#include "mf_oracle_replay.hpp"
#include "mf_platform_fixture.hpp"

#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mf_transform_registry.hpp"

#include <cstring>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mft;

namespace {

constexpr MfGuid kProbeA = mf_guid(0x7a1c0310, 0x5555, 0x4e4e, 0x9f, 0x9f, 1, 2, 3, 4, 5, 0x0a);

class MfPersistentTransforms : public MfPlatformFixture {
protected:
    GuestAddr wstr(const std::u16string& s) {
        const auto b = mf_reg_sz(s);
        return put_bytes(b);
    }
    GuestAddr types(const std::vector<MftTypeInfo>& t) { return put_bytes(mft_types_to_blob(t)); }
    /// A Vitreo IMFAttributes cell holding MFT_CODEC_MERIT_Attribute = @p merit.
    GuestAddr merit_store(u32 merit) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::Attributes, out), S_OK_HR);
        const GuestAddr cell = static_cast<GuestAddr>(rd_ptr(out));
        auto obj = mgr.table().find_as<MfAttributeObject>(cell);
        EXPECT_TRUE(obj != nullptr);
        if (obj) obj->attrs.set_u32(marshaler, MFT_CODEC_MERIT_Attribute, merit);
        return cell;
    }
    u32 register_probe_a(u32 flags = kMftEnumAsync, GuestAddr attrs = 0) {
        const MftTypeInfo h264{MFMediaType_Video, MFVideoFormat_H264}, nv12{MFMediaType_Video, MFVideoFormat_NV12};
        return mgr.transforms().register_persistent(marshaler, kProbeA, MFT_CATEGORY_VIDEO_DECODER, wstr(u"probe"),
                                                    flags, 1, types({h264}), 1, types({nv12}), attrs);
    }
    bool wow32() const { return !is64; }
    std::wstring transform_key() const {
        return std::wstring(kMftTransformsKey) + L"\\" + mft_clsid_key_text(kProbeA);
    }
    MfRegistry& reg() { return *mgr.services().registry; }
    Recording rec() const { return Recording::load("mf_m2_registry_probe", is64 ? 64 : 32); }
};

TEST_P(MfPersistentTransforms, RegisterWritesTheRecordedSchema) {
    const GuestAddr attrs = merit_store(7);
    ASSERT_EQ(register_probe_a(kMftEnumAsync, attrs), S_OK_HR);
    auto r = rec();
    // "schema view64 CLSID_CMSH264DecoderMFT value (Default): REG_SZ size=66"
    EXPECT_NE(r.fact("schema view64 CLSID_CMSH264DecoderMFT value (Default): ").find("REG_SZ"), std::string::npos);
    auto def = reg().query(transform_key(), L"", wow32());
    ASSERT_TRUE(def.has_value());
    EXPECT_EQ(def->reg_type, kRegSz);
    EXPECT_EQ(mf_reg_sz_text(def->data), u"probe");
    // "... value InputTypes: REG_BINARY size=64 count=2 rem=0": 32 bytes per entry.
    EXPECT_NE(r.fact("schema view64 CLSID_CMSH264DecoderMFT value InputTypes: ").find("REG_BINARY"), std::string::npos);
    auto in = reg().query(transform_key(), L"InputTypes", wow32());
    ASSERT_TRUE(in.has_value());
    EXPECT_EQ(in->reg_type, kRegBinary);
    EXPECT_EQ(in->data.size(), 32u);
    EXPECT_EQ(reg().query(transform_key(), L"OutputTypes", wow32())->data.size(), 32u);
    // "schema view64 MFTFlags: REG_DWORD=5 zero=0 other-type=0": REG_DWORD, never 0.
    EXPECT_NE(r.fact("schema view64 MFTFlags: ").find("REG_DWORD=5 zero=0 other-type=0"), std::string::npos);
    auto fl = reg().query(transform_key(), L"MFTFlags", wow32());
    ASSERT_TRUE(fl.has_value());
    EXPECT_EQ(fl->reg_type, kRegDword);
    u32 flags = 0;
    std::memcpy(&flags, fl->data.data(), 4);
    EXPECT_EQ(flags, kMftEnumAsync);
    // "schema view64 Attributes: REG_BINARY=3 other-type=0 blob ok=3 bad=0": an AFMI blob.
    EXPECT_NE(r.fact("schema view64 Attributes: ").find("REG_BINARY=3 other-type=0 blob ok=3 bad=0"), std::string::npos);
    auto at = reg().query(transform_key(), L"Attributes", wow32());
    ASSERT_TRUE(at.has_value());
    EXPECT_EQ(at->reg_type, kRegBinary);
    auto items = MfAttributeStore::parse_blob(at->data);
    ASSERT_TRUE(items.has_value());
    ASSERT_EQ(items->size(), 1u);
    EXPECT_EQ((*items)[0].key, MFT_CODEC_MERIT_Attribute);
    EXPECT_EQ((*items)[0].u32v, 7u);
    // "Categories clsid subkeys: 57 braces=0 ...": Categories\<category>\<clsid>, no braces.
    EXPECT_TRUE(reg().key_exists(std::wstring(kMftCategoriesKey) + L"\\" + mft_clsid_key_text(MFT_CATEGORY_VIDEO_DECODER) +
                                     L"\\" + mft_clsid_key_text(kProbeA),
                                 wow32()));
    // A SYNCMFT registration with flags 0 writes no MFTFlags (in-box keys carry none).
    ASSERT_EQ(register_probe_a(0), S_OK_HR);
    EXPECT_FALSE(reg().query(transform_key(), L"MFTFlags", wow32()).has_value());
    EXPECT_FALSE(reg().query(transform_key(), L"Attributes", wow32()).has_value());
    (void)release(MfIface::Attributes, attrs);
}

TEST_P(MfPersistentTransforms, HkcuValueNamesAreRead) {
    // HKCU holds per-user handler registrations ("== Handler registry": the
    // probe's .vitreoprobe value under HKCU ByteStreamHandlers was found by the
    // resolver). HKCU\Software is one view for both bitnesses (Learn
    // "Registry Keys Affected by WOW64"); HKLM keeps its two views.
    using namespace vitreo::capsule;
    const std::wstring path = L"SOFTWARE\\Microsoft\\Windows Media Foundation\\ByteStreamHandlers";
    auto h = fixture_registry.open_key(HKEY_CURRENT_USER, path + L"\\.vitreoprobe", true, RegView::Native64);
    ASSERT_TRUE(h.is_ok());
    ASSERT_TRUE(fixture_registry
                    .set_value(h.value(), L"{5B9D2E71-0C84-4A3F-A612-7E45D903BB6C}",
                               RegValue{RegType::Sz, std::wstring(L"vitreo probe")})
                    .is_ok());
    fixture_registry.close_key(h.value());
    for (const bool w : {false, true}) {
        const auto subs = reg().hive_subkeys(MfHive::CurrentUser, path, w);
        ASSERT_EQ(subs.size(), 1u);
        EXPECT_EQ(subs[0], L".vitreoprobe");
        const auto names = reg().hive_value_names(MfHive::CurrentUser, path + L"\\.vitreoprobe", w);
        ASSERT_EQ(names.size(), 1u);
        EXPECT_EQ(names[0], L"{5B9D2E71-0C84-4A3F-A612-7E45D903BB6C}");
        // Not visible under HKLM in either view.
        EXPECT_TRUE(reg().hive_subkeys(MfHive::LocalMachine, path, w).empty());
        EXPECT_TRUE(reg().subkeys(path, w).empty());
    }
    EXPECT_TRUE(reg().hive_value_names(MfHive::CurrentUser, path + L"\\.absent", false).empty());
}

TEST_P(MfPersistentTransforms, GetInfoRoundTrip) {
    const GuestAddr attrs = merit_store(7);
    ASSERT_EQ(register_probe_a(kMftEnumAsync, attrs), S_OK_HR);
    (void)release(MfIface::Attributes, attrs);
    const usize live0 = task_live.size();
    const GuestAddr name = out_ptr(), in = out_ptr(), out = out_ptr(), st = out_ptr();
    const GuestAddr cin = alloc(4), cout = alloc(4);
    fill(cin, 4, 0xCC);
    fill(cout, 4, 0xCC);
    ASSERT_EQ(mgr.transforms().get_info(marshaler, kProbeA, name, in, cin, out, cout, st), S_OK_HR);
    std::vector<u8> nb = read_bytes(static_cast<GuestAddr>(rd_ptr(name)), 12);
    EXPECT_EQ(mf_reg_sz_text(nb), u"probe");
    EXPECT_EQ(rd32(cin), 1u);
    EXPECT_EQ(rd32(cout), 1u);
    auto ti = mft_types_from_blob(read_bytes(static_cast<GuestAddr>(rd_ptr(in)), 32));
    ASSERT_TRUE(ti.has_value());
    EXPECT_EQ((*ti)[0].subtype, MFVideoFormat_H264);
    const GuestAddr store = static_cast<GuestAddr>(rd_ptr(st));
    auto obj = mgr.table().find_as<MfAttributeObject>(store);
    ASSERT_TRUE(obj != nullptr);
    EXPECT_EQ(obj->attrs.get_u32(MFT_CODEC_MERIT_Attribute).value_or(0), 7u);
    // Every returned block is CoTaskMem the caller frees.
    EXPECT_EQ(task_live.size(), live0 + 3);
    mgr.services().task_free(static_cast<GuestAddr>(rd_ptr(name)));
    mgr.services().task_free(static_cast<GuestAddr>(rd_ptr(in)));
    mgr.services().task_free(static_cast<GuestAddr>(rd_ptr(out)));
    EXPECT_EQ(task_live.size(), live0);
    (void)release(MfIface::Attributes, store);

    // The recorded NULL-out combinations on H.264, replayed on probe-a.
    auto r = rec();
    const GuestAddr n2 = out_ptr();
    EXPECT_EQ(mgr.transforms().get_info(marshaler, kProbeA, n2, 0, 0, 0, 0, 0),
              r.row("MFTGetInfo(H264, name only)").hr);
    EXPECT_NE(rd_ptr(n2), 0u);  // "name=set"
    const GuestAddr i3 = out_ptr(), o3 = out_ptr(), ci3 = alloc(4), co3 = alloc(4);
    EXPECT_EQ(mgr.transforms().get_info(marshaler, kProbeA, 0, i3, ci3, o3, co3, 0),
              r.row("MFTGetInfo(H264, types only)").hr);
    EXPECT_EQ(rd32(ci3), 1u);
    const GuestAddr ci4 = alloc(4);
    fill(ci4, 4, 0xCC);
    // "MFTGetInfo(H264, pcIn with NULL ppIn) -> 00000000 nin=0"
    EXPECT_EQ(mgr.transforms().get_info(marshaler, kProbeA, 0, 0, ci4, 0, 0, 0),
              r.row("MFTGetInfo(H264, pcIn with NULL ppIn)").hr);
    EXPECT_EQ(rd32(ci4), 0u);
    const GuestAddr a5 = out_ptr();
    EXPECT_EQ(mgr.transforms().get_info(marshaler, kProbeA, 0, 0, 0, 0, 0, a5),
              r.row("MFTGetInfo(H264, attributes only)").hr);
    EXPECT_NE(rd_ptr(a5), 0u);
    (void)release(MfIface::Attributes, static_cast<GuestAddr>(rd_ptr(a5)));
    EXPECT_EQ(mgr.transforms().get_info(marshaler, kProbeA, 0, 0, 0, 0, 0, 0), r.row("MFTGetInfo(H264, all NULL)").hr);
    // "MFTGetInfo(H264, ppIn with NULL pcIn): exception c0000005 in=null"
    EXPECT_NE(r.fact("MFTGetInfo(H264, ppIn with NULL pcIn): ").find("exception c0000005 in=null"), std::string::npos);
    const GuestAddr i6 = out_ptr();
    (void)mgr.transforms().get_info(marshaler, kProbeA, 0, i6, 0, 0, 0, 0);
    EXPECT_TRUE(pending_av());
    clear_pending();
    EXPECT_EQ(rd_ptr(i6), 0u);
}

TEST_P(MfPersistentTransforms, GetInfoUnknownClsid) {
    // "MFTGetInfo(CLSID_MSH265DecoderMFT) -> 80070002 name=null in=null nin=0 out=null nout=0 attrs=null"
    const Row want = rec().row("MFTGetInfo(CLSID_MSH265DecoderMFT)", "Catalogue types");
    const GuestAddr name = out_ptr(), in = out_ptr(), out = out_ptr(), st = out_ptr();
    const GuestAddr cin = alloc(4), cout = alloc(4);
    fill(cin, 4, 0xCC);
    fill(cout, 4, 0xCC);
    EXPECT_EQ(mgr.transforms().get_info(marshaler, CLSID_MSH265DecoderMFT, name, in, cin, out, cout, st), want.hr);
    EXPECT_EQ(want.rest, "name=null in=null nin=0 out=null nout=0 attrs=null");
    EXPECT_EQ(rd_ptr(name), 0u);
    EXPECT_EQ(rd_ptr(in), 0u);
    EXPECT_EQ(rd32(cin), 0u);
    EXPECT_EQ(rd_ptr(out), 0u);
    EXPECT_EQ(rd32(cout), 0u);
    EXPECT_EQ(rd_ptr(st), 0u);
}

TEST_P(MfPersistentTransforms, UnregisterRemovesKeysAndCategory) {
    ASSERT_EQ(register_probe_a(), S_OK_HR);
    EXPECT_EQ(mgr.transforms().read_persistent(MFT_CATEGORY_VIDEO_DECODER, wow32()).size(), 1u);
    EXPECT_EQ(mgr.transforms().unregister_persistent(marshaler, kProbeA), S_OK_HR);
    EXPECT_FALSE(reg().key_exists(transform_key(), wow32()));
    EXPECT_TRUE(reg()
                    .subkeys(std::wstring(kMftCategoriesKey) + L"\\" + mft_clsid_key_text(MFT_CATEGORY_VIDEO_DECODER),
                             wow32())
                    .empty());
    EXPECT_TRUE(mgr.transforms().read_persistent(MFT_CATEGORY_VIDEO_DECODER, wow32()).empty());
}

TEST_P(MfPersistentTransforms, UnregisterUnknown) {
    // "MFTUnregister(probe-a never registered) -> 00000000"
    EXPECT_EQ(mgr.transforms().unregister_persistent(marshaler, kProbeA),
              rec().row("MFTUnregister(probe-a never registered)").hr);
}

TEST_P(MfPersistentTransforms, ReRegisterReplacesEntryAndCategory) {
    ASSERT_EQ(register_probe_a(), S_OK_HR);
    const MftTypeInfo aac{MFMediaType_Audio, MFAudioFormat_AAC};
    ASSERT_EQ(mgr.transforms().register_persistent(marshaler, kProbeA, MFT_CATEGORY_AUDIO_DECODER, wstr(u"second"), 0, 1,
                                                   types({aac}), 0, 0, 0),
              S_OK_HR);
    EXPECT_TRUE(mgr.transforms().read_persistent(MFT_CATEGORY_VIDEO_DECODER, wow32()).empty());
    auto a = mgr.transforms().read_persistent(MFT_CATEGORY_AUDIO_DECODER, wow32());
    ASSERT_EQ(a.size(), 1u);
    EXPECT_EQ(a[0].name, u"second");
    EXPECT_EQ(a[0].flags, 0u);
    EXPECT_TRUE(a[0].outputs.empty());
    EXPECT_FALSE(reg().query(transform_key(), L"OutputTypes", wow32()).has_value());
}

TEST_P(MfPersistentTransforms, Wow64ViewIsSeparate) {
    // Learn MFTRegister remarks: a 32-bit process writes the 32-bit view.
    ASSERT_EQ(register_probe_a(), S_OK_HR);
    EXPECT_EQ(mgr.transforms().read_persistent(MFT_CATEGORY_VIDEO_DECODER, wow32()).size(), 1u);
    EXPECT_TRUE(mgr.transforms().read_persistent(MFT_CATEGORY_VIDEO_DECODER, !wow32()).empty());
}

TEST_P(MfPersistentTransforms, MalformedEntriesAreSkipped) {
    const auto put = [&](const MfGuid& clsid, const std::wstring& name, MfRegistry::Value v, bool category = true) {
        const std::wstring key = std::wstring(kMftTransformsKey) + L"\\" + mft_clsid_key_text(clsid);
        if (!name.empty() || v.reg_type != 0) ASSERT_EQ(reg().set(key, name, v, wow32()), 0u);
        ASSERT_EQ(reg().set(key, L"", MfRegistry::Value{kRegSz, mf_reg_sz(u"x")}, wow32()), 0u);
        if (category) {
            ASSERT_EQ(reg().create_key(std::wstring(kMftCategoriesKey) + L"\\" +
                                           mft_clsid_key_text(MFT_CATEGORY_VIDEO_DECODER) + L"\\" +
                                           mft_clsid_key_text(clsid),
                                       wow32()),
                      0u);
        }
    };
    const MfGuid bad_in = mf_guid(0x7a1c0320, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1);
    const MfGuid bad_attr = mf_guid(0x7a1c0320, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2);
    const MfGuid bad_flags = mf_guid(0x7a1c0320, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3);
    const MfGuid no_key = mf_guid(0x7a1c0320, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4);
    const MfGuid good = mf_guid(0x7a1c0320, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5);
    put(bad_in, L"InputTypes", MfRegistry::Value{kRegBinary, std::vector<u8>(33, 1)});
    put(bad_attr, L"Attributes", MfRegistry::Value{kRegBinary, {1, 2, 3, 4, 5, 6, 7, 8, 9}});
    put(bad_flags, L"MFTFlags", MfRegistry::Value{kRegBinary, {2, 0, 0, 0}});
    put(good, L"InputTypes",
        MfRegistry::Value{kRegBinary, mft_types_to_blob({{MFMediaType_Video, MFVideoFormat_H264}})});
    // A Categories entry with no Transforms key.
    ASSERT_EQ(reg().create_key(std::wstring(kMftCategoriesKey) + L"\\" + mft_clsid_key_text(MFT_CATEGORY_VIDEO_DECODER) +
                                   L"\\" + mft_clsid_key_text(no_key),
                               wow32()),
              0u);
    auto list = mgr.transforms().read_persistent(MFT_CATEGORY_VIDEO_DECODER, wow32());
    ASSERT_EQ(list.size(), 4u);  // no_key is skipped
    for (const auto& e : list) {
        ASSERT_TRUE(e.clsid.has_value());
        EXPECT_NE(*e.clsid, no_key);
        EXPECT_EQ(e.name, u"x");
        if (*e.clsid == bad_in) EXPECT_TRUE(e.inputs.empty());
        if (*e.clsid == bad_attr) EXPECT_TRUE(e.attributes_blob.empty());
        if (*e.clsid == bad_flags) EXPECT_EQ(e.flags, 0u);
        if (*e.clsid == good) EXPECT_EQ(e.inputs.size(), 1u);
    }
}

INSTANTIATE_TEST_SUITE_P(Bits, MfPersistentTransforms, ::testing::Bool(), bits_name);

} // namespace
