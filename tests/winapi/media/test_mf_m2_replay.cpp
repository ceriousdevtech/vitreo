// Every row of the M2 registration recording
// (mf_m2_registry_probe{64,32}.expected) and of the M0 enumeration sections
// (mf_video_mft_probe "Enumeration video", mf_audio_mft_probe "Enumeration
// audio") has an owner: a named test that asserts it, or an entry of the
// not-reproduced table with its reason. A row in neither fails.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct Owner {
    const char* prefix;  // a row is owned by the longest matching prefix
    const char* test;    // "Suite.Test" (parameterized instances match)
};

// Rows asserted by a test.
const Owner kOwners[] = {
    // ---- mf_m2_registry_probe "== Registry schema"
    {"schema Transforms: ", "MfPersistentTransforms.Wow64ViewIsSeparate"},
    {"schema views subkeys: ", "MfPersistentTransforms.Wow64ViewIsSeparate"},
    {"schema view64 CLSID_", "MfPersistentTransforms.RegisterWritesTheRecordedSchema"},
    {"schema view32 CLSID_", "MfPersistentTransforms.RegisterWritesTheRecordedSchema"},
    {"schema view64 CLSID_CMSH264DecoderMFT key: ", "MfTransformTypesPure.GuidTextForms"},
    {"schema view64 CLSID_MSH265DecoderMFT", "MfTransformCataloguePure.EntriesMatchRecordings"},
    {"schema view32 CLSID_MSH265DecoderMFT", "MfTransformCataloguePure.EntriesMatchRecordings"},
    {"schema view64 MFTFlags: ", "MfPersistentTransforms.RegisterWritesTheRecordedSchema"},
    {"schema view32 MFTFlags: ", "MfPersistentTransforms.RegisterWritesTheRecordedSchema"},
    {"schema view64 Attributes: ", "MfPersistentTransforms.RegisterWritesTheRecordedSchema"},
    {"schema view32 Attributes: ", "MfPersistentTransforms.RegisterWritesTheRecordedSchema"},
    {"schema view64 InputTypes: ", "MfPersistentTransforms.MalformedEntriesAreSkipped"},
    {"schema view32 InputTypes: ", "MfPersistentTransforms.MalformedEntriesAreSkipped"},
    {"schema view64 Categories", "MfPersistentTransforms.RegisterWritesTheRecordedSchema"},
    {"schema view32 Categories", "MfPersistentTransforms.RegisterWritesTheRecordedSchema"},
    {"schema view64 Preferred", "MfTransformCataloguePure.EntriesMatchRecordings"},
    {"schema view32 Preferred", "MfTransformCatalogue.SeedWritesBothViews"},
    {"schema view64 Transforms non-clsid subkey: ", "MfTransformCatalogue.SeedIsIdempotent"},
    {"schema view32 Transforms non-clsid subkey: ", "MfTransformCatalogue.SeedIsIdempotent"},
    {"schema HardwareMFT ", "MfTransformEnum.HardwareGate"},
    // ---- "== Catalogue types"
    {"catalogue ", "MfTransformCataloguePure.EntriesMatchRecordings"},
    {"catalogue audio MPEG MFTEnumEx", "MfTransformEnum.RecordedCountsForCatalogue"},
    {"catalogue video processor MFTEnumEx", "MfTransformEnum.RecordedCountsForCatalogue"},
    {"MFTGetInfo(CLSID_", "MfTransformCataloguePure.EntriesMatchRecordings"},
    {"MFTGetInfo(CLSID_MSH265DecoderMFT)", "MfPersistentTransforms.GetInfoUnknownClsid"},
    {"MFTGetInfo(H264, ", "MfPersistentTransforms.GetInfoRoundTrip"},
    // ---- "== Enumeration order"
    {"order ", "MfTransformEnum.UnsortedAndSortedOrder"},
    // ---- "== Matching"
    {"match in ", "MfTransformTypesPure.MatchRulesFollowRecording"},
    {"match out ", "MfTransformTypesPure.MatchRulesFollowRecording"},
    {"match NULL in NULL out", "MfTransformTypesPure.MatchRulesFollowRecording"},
    {"match wildcard ", "MfTransformTypesPure.MatchRulesFollowRecording"},
    {"match no-input ", "MfTransformTypesPure.MatchRulesFollowRecording"},
    {"match major-null ", "MfTransformTypesPure.MatchRulesFollowRecording"},
    {"match register ", "MfLocalTransforms.RegisterAndSnapshotOrder"},
    {"match unregister ", "MfLocalTransforms.RegisterAndSnapshotOrder"},
    {"match local by-clsid ", "MfActivate.AttributesInRecordedOrder"},
    {"match category ", "MfTransformEnum.CategoryWildcard"},
    {"match unknown category", "MfTransformEnum.CategoryWildcard"},
    // ---- "== Enum arguments"
    {"MFTEnumEx ", "MfTransformEnum.ArgumentRows"},
    {"MFTEnumEx(H264, flags ", "MfTransformEnum.ArgumentRows"},
    {"MFTEnum ", "MfTransformEnum.LegacyMftEnum"},
    {"MFTEnum2 ", "MfTransformEnum.Enum2AdapterLuid"},
    // ---- "== Local registration"
    {"MFTRegisterLocal(factory-a, Flags=0)", "MfLocalTransforms.FactoryRefBalancedOverRegisterUnregister"},
    {"local factory-a at registration: ", "MfLocalTransforms.FactoryRefBalancedOverRegisterUnregister"},
    {"local raw act 0 attrs", "MfActivate.AttributesInRecordedOrder"},
    {"local factory-a enumerated", "MfTransformEnum.LocalFirstWhenSorted"},
    {"local factory-a CLSID: ", "MfActivate.AttributesInRecordedOrder"},
    {"local factory-a (Flags=0) ", "MfActivate.AttributesInRecordedOrder"},
    {"local factory-a attrs", "MfActivate.AttributesInRecordedOrder"},
    {"MFTRegisterLocal(factory-b, SYNCMFT)", "MfTransformEnum.LocalFirstWhenSorted"},
    {"local factory-b (SYNCMFT) ", "MfActivate.AttributesInRecordedOrder"},
    {"local two factories ", "MfTransformEnum.LocalFirstWhenSorted"},
    {"MFTRegisterLocal(factory-c) after a, b", "MfTransformEnum.LocalFirstWhenSorted"},
    {"MFTRegisterLocalByCLSID(probe-c) after factories", "MfTransformEnum.LocalFirstWhenSorted"},
    {"local three factories ", "MfTransformEnum.LocalFirstWhenSorted"},
    {"MFTUnregisterLocalByCLSID(probe-c)", "MfTransformEnum.LocalFirstWhenSorted"},
    {"MFTUnregisterLocal(factory-c)", "MfTransformEnum.LocalFirstWhenSorted"},
    {"local register ", "MfTransformEnum.FlagFiltering"},
    {"local kinds", "MfTransformEnum.FlagFiltering"},
    {"local unregister ", "MfTransformEnum.FlagFiltering"},
    {"local probe-c (ASYNCMFT) ", "MfActivate.AttributesInRecordedOrder"},
    {"MFTEnum(legacy, H264) with locals", "MfTransformEnum.LegacyMftEnum"},
    {"local factory-a ActivateObject", "MfActivate.IdentityRowsPerKind"},
    {"local factory-a object refs", "MfActivate.IdentityRowsPerKind"},
    {"local factory-a DetachObject", "MfActivate.IdentityRowsPerKind"},
    {"local factory-a ShutdownObject", "MfActivate.IdentityRowsPerKind"},
    {"local factory-a last object refs", "MfActivate.IdentityRowsPerKind"},
    {"local CreateInstance ", "MfActivate.CreateFailurePassesThrough"},
    {"local ActivateObject(", "MfActivate.CreateFailurePassesThrough"},
    {"local ActivateObject NULL out", "MfActivate.CreateFailurePassesThrough"},
    {"MFTRegisterLocal(factory-a) twice", "MfLocalTransforms.FactoryRefBalancedOverRegisterUnregister"},
    {"MFTUnregisterLocal(factory-a)", "MfLocalTransforms.FactoryRefBalancedOverRegisterUnregister"},
    {"local factory-a refs after unregistration", "MfLocalTransforms.FactoryRefBalancedOverRegisterUnregister"},
    {"local activate kept across MFTUnregisterLocal", "MfActivate.AllGuestRefsBalanced"},
    {"local factory-b refs with only the kept activate", "MfActivate.AllGuestRefsBalanced"},
    {"local factory-b refs after the kept activate released", "MfActivate.AllGuestRefsBalanced"},
    {"MFTUnregisterLocal(NULL)", "MfLocalTransforms.UnregisterAllWithNull"},
    {"MFTUnregisterLocalByCLSID(probe-a) after NULL", "MfLocalTransforms.UnregisterAllWithNull"},
    {"MFTRegisterLocal NULL name", "MfLocalTransforms.ArgumentFailuresMatchRecording"},
    {"MFTRegisterLocal GUID_NULL category", "MfLocalTransforms.ArgumentFailuresMatchRecording"},
    {"MFTRegisterLocalByCLSID(GUID_NULL)", "MfLocalTransforms.ArgumentFailuresMatchRecording"},
    {"MFTRegisterLocal(NULL factory)", "MfLocalTransforms.ArgumentFailuresMatchRecording"},
    {"MFTRegisterLocal cInputTypes=1 NULL array", "MfLocalTransforms.ArgumentFailuresMatchRecording"},
    {"MFTRegisterLocal cOutputTypes=1 NULL array", "MfLocalTransforms.ArgumentFailuresMatchRecording"},
    {"MFTRegisterLocalByCLSID(NULL clsid)", "MfTransformExports.RegisterLocalEnumActivateThroughExports"},
    {"MFTRegisterLocalByCLSID(probe-a, no COM class)", "MfActivate.IdentityRowsPerKind"},
    {"local probe-a ", "MfActivate.IdentityRowsPerKind"},
    {"MFTUnregisterLocalByCLSID(probe-a)", "MfLocalTransforms.UnregisterByClsidUnknownIsNotFound"},
    {"MFTUnregisterLocalByCLSID(GUID_NULL) with a factory registration",
     "MfLocalTransforms.UnregisterByClsidUnknownIsNotFound"},
    {"local MFShutdown", "MfLocalTransforms.LocalsEndAtLastShutdown"},
    {"local MFStartup", "MfLocalTransforms.LocalsEndAtLastShutdown"},
    {"local survives MFShutdown+MFStartup", "MfLocalTransforms.LocalsEndAtLastShutdown"},
    {"MFTRegisterLocal(factory-a, SYNCMFT|FIELDOFUSE)", "MfActivate.FieldOfUseUnlock"},
    {"fieldofuse ", "MfActivate.FieldOfUseUnlock"},
    {"local final refs", "MfLocalTransforms.FactoryRefBalancedOverRegisterUnregister"},
    // ---- "== MFTUnregister and MFCreateTransformActivate"
    {"MFTUnregister(probe-a never registered)", "MfPersistentTransforms.UnregisterUnknown"},
    {"MFCreateTransformActivate", "MfActivate.TransformActivateRows"},
    {"transform activate ", "MfActivate.TransformActivateRows"},
    // ---- "== Packaged HEVC"
    {"MFTEnum(legacy, HEVC)", "MfTransformEnum.LegacyMftEnum"},
    {"HEVC CoCreateInstance(CLSID_MSH265DecoderMFT)", "MfActivate.TransformActivateRows"},
    {"HEVC ", "MfActivate.IdentityRowsPerKind"},
    // ---- "== Plugin control"
    {"MFGetPluginControl", "MfPluginControlTest.SingletonPerProcess"},
    {"plugin QI ", "MfPluginControlTest.SingletonPerProcess"},
    {"plugin GetPreferredClsid(", "MfPluginControlTest.SeededFromRegistry"},
    {"plugin GetPreferredClsidByIndex", "MfPluginControlTest.MethodResultsMatchRecording"},
    {"plugin GetDisabledByIndex", "MfPluginControlTest.MethodResultsMatchRecording"},
    {"plugin IsDisabled", "MfPluginControlTest.MethodResultsMatchRecording"},
    {"plugin SetDisabled", "MfPluginControlTest.MethodResultsMatchRecording"},
    {"plugin disabled ", "MfTransformEnum.DisabledOnlyFilteredWhenSorting"},
    {"plugin after MFShutdown+MFStartup", "MfPluginControlTest.ChangesStayInProcess"},
    {"plugin register local probe-a", "MfTransformEnum.PreferredAndPolicyLists"},
    {"plugin SetPreferredClsid", "MfPluginControlTest.MethodResultsMatchRecording"},
    {"plugin GetPreferredClsid after", "MfPluginControlTest.MethodResultsMatchRecording"},
    {"plugin preferred probe-a ", "MfTransformEnum.PreferredAndPolicyLists"},
    {"policy sequence ", "MfPluginControlTest.PolicySequencesMatchRecording"},
    {"plugin SetPolicy", "MfPluginControlTest.PolicySequencesMatchRecording"},
    {"plugin policy ", "MfTransformEnum.PreferredAndPolicyLists"},
    {"plugin registry: ", "MfPluginControlTest.ChangesStayInProcess"},
    // ---- "== MFGetMFTMerit"
    {"merit H264 decoder", "MfTransformEnum.GetMftMeritRows"},
    {"MFGetMFTMerit(", "MfTransformEnum.GetMftMeritRows"},
    // ---- "== Activate stores"
    {"stores ", "MfActivate.ActivateStores"},
    // ---- mf_video_mft_probe "Enumeration video" / mf_audio_mft_probe "Enumeration audio"
    {"video MFTEnumEx(", "MfTransformEnum.RecordedCountsForCatalogue"},
    {"audio MFTEnumEx(", "MfTransformEnum.RecordedCountsForCatalogue"},
    {"video MFVideoFormat_", "MfTransformCataloguePure.EntriesMatchRecordings"},
    {"audio MFAudioFormat_", "MfTransformCataloguePure.EntriesMatchRecordings"},
    {"audio MFVideoFormat_D16", "MfTransformCataloguePure.EntriesMatchRecordings"},
    {"video MFVideoFormat_H264 act 0 attrs", "MfActivate.AttributesInRecordedOrder"},
    {"video MFVideoFormat_HEVC act 0 attrs", "MfActivate.AttributesInRecordedOrder"},
    {"video MFVideoFormat_H264 act 0 MFT_", "MfActivate.AttributesInRecordedOrder"},
    {"video MFVideoFormat_HEVC act 0 MFT_", "MfActivate.AttributesInRecordedOrder"},
    {"video MFVideoFormat_H264 act 0 clsid", "MfTransformEnum.RecordedCountsForCatalogue"},
    {"video MFVideoFormat_HEVC act 0 clsid", "MfTransformEnum.RecordedCountsForCatalogue"},
    {"H264 decoder clsid", "MfTransformEnum.RecordedCountsForCatalogue"},
    {"HEVC decoder clsid", "MfTransformEnum.RecordedCountsForCatalogue"},
    {"AAC decoder clsid", "MfTransformEnum.RecordedCountsForCatalogue"},
    {"MP3 decoder clsid", "MfTransformEnum.RecordedCountsForCatalogue"},
    {"MFTGetInfo(CLSID_CMSH264DecoderMFT) -> 00000000 in=2", "MfTransformCataloguePure.EntriesMatchRecordings"},
    {"MFTGetInfo in ", "MfTransformCataloguePure.EntriesMatchRecordings"},
    {"MFTGetInfo out ", "MfTransformCataloguePure.EntriesMatchRecordings"},
    {"MFTRegisterLocalByCLSID(probe clsid, H264 to NV12)", "MfTransformEnum.LocalFirstWhenSorted"},
    {"with local registration act ", "MfTransformEnum.LocalFirstWhenSorted"},
    {"MFTEnumEx with local registration", "MfTransformEnum.LocalFirstWhenSorted"},
    {"MFTEnumEx(SYNCMFT only) count with local registration", "MfTransformEnum.LocalFirstWhenSorted"},
    {"MFTUnregisterLocalByCLSID(probe clsid)", "MfLocalTransforms.UnregisterByClsidUnknownIsNotFound"},
    {"MFTUnregisterLocalByCLSID twice", "MfLocalTransforms.UnregisterByClsidUnknownIsNotFound"},
    {"MFTEnum(legacy, H264) count", "MfTransformEnum.LegacyMftEnum"},
};

struct NotReproduced {
    const char* prefix;
    const char* contains;  // also required in the row ("" = any)
    const char* reason;
};

// Rows no Vitreo test asserts, each with its reason (the only kinds allowed:
// probe bookkeeping, friendly-name lengths, HEVC's undocumented package
// attributes, Windows components Vitreo does not register, and counts of
// Windows' own registry contents).
const NotReproduced kNotReproduced[] = {
    {"probe: ", "", "probe bookkeeping"},
    {"os: ", "", "probe bookkeeping"},
    {"session: ", "", "probe bookkeeping"},
    {"com: ", "", "probe bookkeeping"},
    {"MFStartup(MF_VERSION, MFSTARTUP_FULL)", "", "probe bookkeeping"},
    {"registry: unchanged", "", "probe self-check (the probe changed nothing on the oracle)"},
    {"faults: ", "", "probe self-check"},
    {"", "str len=", "friendly-name length: Vitreo's names are its own"},
    {"video MFVideoFormat_HEVC act 0 attrs {", "", "HEVC package-identity attribute in no SDK header"},
    {"", "other entries", "Windows components Vitreo does not register"},
    {"catalogue video effect MFTEnumEx", "", "lists Windows effects Vitreo does not register (CLSID_CColorConvertDMO is asserted)"},
    {"catalogue audio effect MFTEnumEx", "", "lists Windows effects Vitreo does not register (CLSID_CResamplerMediaObject is asserted)"},
    {"schema view64 Transforms: ", "", "counts of Windows' own registry keys"},
    {"schema view32 Transforms: ", "", "counts of Windows' own registry keys"},
    {"schema view64 PreferredByOutputType", "", "encoder preferences of Windows encoders Vitreo does not register"},
    {"schema view32 PreferredByOutputType", "", "encoder preferences of Windows encoders Vitreo does not register"},
    {"schema view64 Preferred values: ", "", "counts of Windows' own Preferred list"},
    {"schema view32 Preferred values: ", "", "counts of Windows' own Preferred list"},
    {"schema view64 Preferred name forms: ", "", "text forms of Windows' own Preferred values (Vitreo writes braced upper case)"},
    {"schema view32 Preferred name forms: ", "", "text forms of Windows' own Preferred values (Vitreo writes braced upper case)"},
    {"schema view64 Preferred data forms: ", "", "text forms of Windows' own Preferred values (Vitreo writes braced upper case)"},
    {"schema view32 Preferred data forms: ", "", "text forms of Windows' own Preferred values (Vitreo writes braced upper case)"},
    {"schema view64 CLSID_CResamplerMediaObject subkey", "", "a Windows-only subkey of the resampler's key"},
    {"schema view32 CLSID_CResamplerMediaObject subkey", "", "a Windows-only subkey of the resampler's key"},
    {"plugin GetPreferredClsid(MediaSource, .mp4)", "", "media-source plug-ins arrive with M5"},
    {"plugin GetPreferredClsidByIndex(MF_Plugin_Type_MediaSource)", "", "media-source plug-ins arrive with M5"},
    {"MFTEnum NULL types", "", "counts Windows' own decoders"},
    {"local factory-a refs with an activate alive", "", "references Windows' enumeration holds internally; Vitreo's balance is asserted (MfActivate.AllGuestRefsBalanced)"},
    {"MFTUnregisterLocal(factory-b) with an activate alive", "", "references Windows' enumeration holds internally; Vitreo's balance is asserted (MfActivate.AllGuestRefsBalanced)"},
};

bool starts_with(const std::string& s, const std::string& p) { return s.rfind(p, 0) == 0; }

bool test_exists(const std::string& owner) {
    const std::size_t dot = owner.find('.');
    const std::string suite = owner.substr(0, dot), test = owner.substr(dot + 1);
    const auto* u = ::testing::UnitTest::GetInstance();
    for (int i = 0; i < u->total_test_suite_count(); ++i) {
        const auto* s = u->GetTestSuite(i);
        const std::string sn = s->name();
        if (sn != suite && !(sn.size() > suite.size() && sn.compare(sn.size() - suite.size() - 1, std::string::npos, "/" + suite) == 0))
            continue;
        for (int j = 0; j < s->total_test_count(); ++j) {
            const std::string tn = s->GetTestInfo(j)->name();
            if (tn == test || starts_with(tn, test + "/")) return true;
        }
    }
    return false;
}

std::vector<std::pair<std::string, std::string>> rows_of(const std::string& file) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + file, std::ios::binary);
    EXPECT_TRUE(in.good()) << file;
    std::vector<std::pair<std::string, std::string>> out;
    std::string line, section;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (starts_with(line, "== ")) {
            section = line.substr(3);
            continue;
        }
        if (starts_with(line, "bits: ")) continue;  // probe bookkeeping
        out.emplace_back(section, line);
    }
    return out;
}

TEST(MfM2Replay, EveryRecordedRowHasAnOwner) {
    for (const auto& o : kOwners) EXPECT_TRUE(test_exists(o.test)) << o.test << " (owner of '" << o.prefix << "')";
    struct File { std::string name; std::vector<std::string> sections; };
    const File files[] = {
        {"mf_m2_registry_probe64.expected", {}}, {"mf_m2_registry_probe32.expected", {}},
        {"mf_video_mft_probe64.expected", {"Enumeration video"}}, {"mf_video_mft_probe32.expected", {"Enumeration video"}},
        {"mf_audio_mft_probe64.expected", {"Enumeration audio"}}, {"mf_audio_mft_probe32.expected", {"Enumeration audio"}},
    };
    std::size_t rows = 0, owned = 0, excused = 0;
    for (const auto& f : files) {
        for (const auto& [section, line] : rows_of(f.name)) {
            if (!f.sections.empty() && std::find(f.sections.begin(), f.sections.end(), section) == f.sections.end()) continue;
            ++rows;
            bool skip = false;
            for (const auto& n : kNotReproduced) {
                if (starts_with(line, n.prefix) && line.find(n.contains) != std::string::npos) { skip = true; break; }
            }
            if (skip) { ++excused; continue; }
            const Owner* best = nullptr;
            for (const auto& o : kOwners) {
                if (starts_with(line, o.prefix) && (!best || std::string(o.prefix).size() > std::string(best->prefix).size()))
                    best = &o;
            }
            EXPECT_NE(best, nullptr) << f.name << " [" << section << "]: no owner for '" << line << "'";
            if (best) ++owned;
        }
    }
    EXPECT_GT(rows, 1000u);
    EXPECT_GT(owned, excused);
}

} // namespace
