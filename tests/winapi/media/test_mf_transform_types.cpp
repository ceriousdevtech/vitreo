// MFT_REGISTER_TYPE_INFO handling, the registry type blobs, CLSID text forms,
// the recorded type-matching rule, the capsule-backed registry access and the
// three new interface cells. Values come from mftransform.h / mfobjects.h
// (sizes, slot order) and from
// tests/oracle_data/mf_m2_registry_probe{64,32}.expected (forms and rules
// Learn leaves open), cited per assertion.
#include "mf_oracle_replay.hpp"
#include "mf_platform_fixture.hpp"

#include "capsule/registry/registry.hpp"
#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mf_transform_types.hpp"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mft;

namespace {

class MfTransformTypes : public MfPlatformFixture {};

TEST(MfTransformTypesPure, BlobRoundTripIs32BytesPerEntry) {
    // mf_video_mft_probe: "video MFVideoFormat_H264 act 0 attrs MFT_INPUT_TYPES_Attributes -> 00000000 blob len=64"
    const std::vector<MftTypeInfo> in = {{MFMediaType_Video, MFVideoFormat_H264}, {MFMediaType_Video, MFVideoFormat_H264_ES}};
    const auto blob = mft_types_to_blob(in);
    ASSERT_EQ(blob.size(), 64u);
    // Layout: GUID major then GUID subtype, each Data1 little-endian first.
    EXPECT_EQ(blob[0], 0x76);  // MFMediaType_Video Data1 0x73646976
    EXPECT_EQ(blob[16], 0x48); // MFVideoFormat_H264 Data1 0x34363248
    auto back = mft_types_from_blob(blob);
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(*back, in);
    EXPECT_FALSE(mft_types_from_blob(std::span<const u8>(blob.data(), 63)).has_value());
    EXPECT_TRUE(mft_types_from_blob({}).has_value());
}

TEST_P(MfTransformTypes, GuestArrayReadBothAbis) {
    const std::vector<MftTypeInfo> in = {{MFMediaType_Audio, MFAudioFormat_AAC}, {MFMediaType_Audio, MFAudioFormat_ADTS}};
    const GuestAddr at = put_bytes(mft_types_to_blob(in));
    auto r = mft_read_guest_types(marshaler, at, 2);
    EXPECT_EQ(r.hr, S_OK_HR);
    EXPECT_EQ(r.types, in);
    // mf_m2_registry_probe: "MFTRegisterLocal cInputTypes=1 NULL array -> 00000000": a count with
    // a NULL array is accepted as no types.
    auto nul = mft_read_guest_types(marshaler, 0, 1);
    EXPECT_EQ(nul.hr, S_OK_HR);
    EXPECT_TRUE(nul.types.empty());
    // An unreadable array faults as the native reader would.
    auto bad = mft_read_guest_types(marshaler, 0x7FFF0000u, 1);
    EXPECT_NE(bad.hr, S_OK_HR);
    EXPECT_TRUE(pending_av());
    clear_pending();
}

TEST(MfTransformTypesPure, MatchRulesFollowRecording) {
    auto rec = Recording::load("mf_m2_registry_probe", 64);
    const auto found = [&](const std::string& fact_prefix, const std::string& label) {
        const std::string text = rec.fact(fact_prefix);
        return text.find("found " + label + "=1") != std::string::npos;
    };
    const MftTypeInfo h264{MFMediaType_Video, MFVideoFormat_H264};
    const MftTypeInfo nv12{MFMediaType_Video, MFVideoFormat_NV12};
    const MftTypeInfo vnull{MFMediaType_Video, MfGuid{}};
    const MftTypeInfo nullh{MfGuid{}, MFVideoFormat_H264};
    const MftTypeInfo nulln{MfGuid{}, MfGuid{}};
    const MftTypeInfo audio_h264{MFMediaType_Audio, MFVideoFormat_H264};
    const std::vector<MftTypeInfo> probe_a_in = {h264}, probe_a_out = {nv12};
    EXPECT_EQ(mft_type_matches(probe_a_in, &h264), found("match in Video/H264:", "probe-a"));
    EXPECT_EQ(mft_type_matches(probe_a_in, &vnull), found("match in Video/GUID_NULL:", "probe-a"));
    EXPECT_EQ(mft_type_matches(probe_a_in, &nullh), found("match in GUID_NULL/H264:", "probe-a"));
    EXPECT_EQ(mft_type_matches(probe_a_in, &nulln), found("match in GUID_NULL/GUID_NULL:", "probe-a"));
    EXPECT_EQ(mft_type_matches(probe_a_in, &audio_h264), found("match in Audio/H264:", "probe-a"));
    EXPECT_EQ(mft_type_matches(probe_a_out, &nv12), found("match out Video/NV12:", "probe-a"));
    EXPECT_EQ(mft_type_matches(probe_a_out, &vnull), found("match out Video/GUID_NULL:", "probe-a"));
    EXPECT_EQ(mft_type_matches(probe_a_in, nullptr) && mft_type_matches(probe_a_out, nullptr),
              found("match NULL in NULL out:", "probe-a"));
    const std::vector<MftTypeInfo> wildcard = {vnull};
    EXPECT_EQ(mft_type_matches(wildcard, &h264), found("match wildcard registration by Video/H264:", "probe-b"));
    EXPECT_EQ(mft_type_matches(wildcard, &vnull), found("match wildcard registration by Video/GUID_NULL:", "probe-b"));
    const std::vector<MftTypeInfo> none;
    EXPECT_EQ(mft_type_matches(none, nullptr), found("match no-input registration by NULL in:", "probe-b"));
    EXPECT_EQ(mft_type_matches(none, &h264), found("match no-input registration by Video/H264:", "probe-b"));
    const std::vector<MftTypeInfo> major_null = {nullh};
    EXPECT_EQ(mft_type_matches(major_null, &h264), found("match major-null registration by Video/H264:", "probe-b"));
}

TEST(MfTransformTypesPure, GuidTextForms) {
    auto rec = Recording::load("mf_m2_registry_probe", 64);
    // "schema view64 CLSID_CMSH264DecoderMFT key: present=1 braces=0 case=lower"
    const std::string form = rec.fact("schema view64 CLSID_CMSH264DecoderMFT key: ");
    EXPECT_NE(form.find("braces=0 case=lower"), std::string::npos) << form;
    EXPECT_EQ(mft_clsid_key_text(CLSID_CMSH264DecoderMFT), L"62ce7e72-4c71-4d20-b15d-452831a87d9d");
    EXPECT_EQ(mft_guid_braced_text(CLSID_CMSH264DecoderMFT), L"{62CE7E72-4C71-4D20-B15D-452831A87D9D}");
    for (const wchar_t* t : {L"{62CE7E72-4C71-4D20-B15D-452831A87D9D}", L"62ce7e72-4c71-4d20-b15d-452831a87d9d",
                             L"{62ce7e72-4C71-4d20-B15D-452831a87d9d}"}) {
        auto g = mft_parse_guid_text(std::wstring_view(t));
        ASSERT_TRUE(g.has_value());
        EXPECT_EQ(*g, CLSID_CMSH264DecoderMFT);
    }
    EXPECT_FALSE(mft_parse_guid_text(std::wstring_view(L"Categories")).has_value());
    EXPECT_FALSE(mft_parse_guid_text(std::wstring_view(L"{62ce7e72-4c71-4d20-b15d-452831a87d9d")).has_value());
    EXPECT_FALSE(mft_parse_guid_text(std::wstring_view(L"62ce7e72x4c71-4d20-b15d-452831a87d9d")).has_value());
}

TEST(MfCapsuleRegistry, ViewsAreSeparate) {
    capsule::Registry reg;
    CapsuleMfRegistry r(reg);
    const std::wstring key = L"SOFTWARE\\Classes\\MediaFoundation\\Transforms\\abc";
    const MfRegistry::Value v{kRegSz, mf_reg_sz(u"name")};
    ASSERT_EQ(r.set(key, L"", v, /*wow32=*/true), kErrorSuccess);
    EXPECT_FALSE(r.query(key, L"", false).has_value());
    auto q = r.query(key, L"", true);
    ASSERT_TRUE(q.has_value());
    EXPECT_EQ(q->reg_type, kRegSz);
    EXPECT_EQ(mf_reg_sz_text(q->data), u"name");
    ASSERT_EQ(r.set(key, L"InputTypes", MfRegistry::Value{kRegBinary, {1, 2, 3}}, false), kErrorSuccess);
    EXPECT_FALSE(r.query(key, L"InputTypes", true).has_value());
    EXPECT_EQ(r.query(key, L"InputTypes", false)->data, (std::vector<u8>{1, 2, 3}));
    ASSERT_EQ(r.set(key, L"MFTFlags", MfRegistry::Value{kRegDword, {4, 0, 0, 0}}, false), kErrorSuccess);
    EXPECT_EQ(r.query(key, L"MFTFlags", false)->reg_type, kRegDword);
    // A REG_DWORD of the wrong size keeps its type and bytes (RegSetValueExW stores them).
    ASSERT_EQ(r.set(key, L"Odd", MfRegistry::Value{kRegDword, {1, 2}}, false), kErrorSuccess);
    EXPECT_EQ(r.query(key, L"Odd", false)->reg_type, kRegDword);
    EXPECT_EQ(r.query(key, L"Odd", false)->data.size(), 2u);
    // delete_tree removes the key and its subkeys, in that view only.
    ASSERT_EQ(r.create_key(key + L"\\child\\grandchild", false), kErrorSuccess);
    EXPECT_EQ(r.subkeys(key, false), (std::vector<std::wstring>{L"child"}));
    EXPECT_EQ(r.delete_tree(key, false), kErrorSuccess);
    EXPECT_FALSE(r.key_exists(key, false));
    EXPECT_TRUE(r.key_exists(key, true));
    EXPECT_EQ(r.delete_tree(key, false), kErrorFileNotFound);
    EXPECT_FALSE(r.query(L"SOFTWARE\\NoSuchKey", L"x", false).has_value());
}

TEST(MfObjectTable, NewInterfacesHaveSdkSlotCounts) {
    // mfobjects.h IMFActivate (IMFAttributes + ActivateObject, ShutdownObject,
    // DetachObject), mfidl.h IMFPluginControl2 (+ SetPolicy), mfobjects.h
    // IMFAsyncCallback (GetParameters, Invoke).
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::Activate), 36u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::PluginControl), 10u);
    EXPECT_EQ(MfObjectTable::slot_count(MfIface::AsyncCallback), 5u);
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::Activate, 33), 12u);
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::Activate, 34), 4u);
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::Activate, 35), 4u);
    EXPECT_STREQ(MfObjectTable::slot_method_name(MfIface::Activate, 33), "ActivateObject");
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::PluginControl, 3), 16u);
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::PluginControl, 4), 20u);
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::PluginControl, 6), 12u);
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::PluginControl, 9), 8u);
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::AsyncCallback, 3), 12u);
    EXPECT_EQ(MfObjectTable::slot_stdcall_bytes(MfIface::AsyncCallback, 4), 8u);
    EXPECT_EQ(MfObjectTable::iid(MfIface::Activate), IID_IMFActivate);
    EXPECT_EQ(MfObjectTable::iid(MfIface::PluginControl), IID_IMFPluginControl2);
    EXPECT_EQ(MfObjectTable::iid(MfIface::AsyncCallback), IID_IMFAsyncCallback);
}

INSTANTIATE_TEST_SUITE_P(Bits, MfTransformTypes, ::testing::Bool(), bits_name);

} // namespace
