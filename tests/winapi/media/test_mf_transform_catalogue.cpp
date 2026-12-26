// The built-in transform catalogue against the recordings it is copied from,
// the in-box seeding of the registry, the packaged HEVC registration and the
// host-class lookup.
#include "mf_oracle_replay.hpp"
#include "mf_platform_fixture.hpp"
#include "mf_transform_labels.hpp"

#include <algorithm>

#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/media/mfplat/mf_transform_catalogue.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mf_transform_registry.hpp"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mft;

namespace {

class MfTransformCatalogue : public MfPlatformFixture {
protected:
    bool wow32() const { return !is64; }
};

/// The recorded type list "<prefix>in N: <major> <subtype>" (or out).
std::vector<MftTypeInfo> recorded_types(const Recording& r, const std::string& section, const std::string& prefix,
                                        const char* dir) {
    std::vector<MftTypeInfo> out;
    for (const auto& l : r.section(section)) {
        const std::string p = prefix + dir + " ";
        if (l.rfind(p, 0) != 0) continue;
        const usize colon = l.find(": ", p.size());
        if (colon == std::string::npos) continue;
        auto t = type_of_label(l.substr(colon + 2));
        EXPECT_TRUE(t.has_value()) << l;
        if (t) out.push_back(*t);
    }
    return out;
}

const MftCatalogueEntry* entry_for(const std::optional<MfGuid>& clsid, const MfGuid& category) {
    for (const auto& e : mft_catalogue()) {
        if (e.clsid == clsid && e.category == category) return &e;
    }
    return nullptr;
}

TEST(MfTransformCataloguePure, EntriesMatchRecordings) {
    auto video = Recording::load("mf_video_mft_probe", 64);
    auto audio = Recording::load("mf_audio_mft_probe", 64);
    auto m2 = Recording::load("mf_m2_registry_probe", 64);
    struct Case {
        const Recording* rec;
        std::string section, prefix;
        std::optional<MfGuid> clsid;
        MfGuid category;
    };
    const Case cases[] = {
        {&video, "Enumeration video", "video MFVideoFormat_H264 act 0 ", CLSID_CMSH264DecoderMFT, MFT_CATEGORY_VIDEO_DECODER},
        {&video, "Enumeration video", "video MFVideoFormat_HEVC act 0 ", std::nullopt, MFT_CATEGORY_VIDEO_DECODER},
        {&audio, "Enumeration audio", "audio MFAudioFormat_AAC act 0 ", CLSID_MSAACDecMFT, MFT_CATEGORY_AUDIO_DECODER},
        {&audio, "Enumeration audio", "audio MFAudioFormat_MP3 act 0 ", CLSID_CMP3DecMediaObject, MFT_CATEGORY_AUDIO_DECODER},
        {&m2, "Catalogue types", "catalogue audio MPEG CLSID_CMSMPEGAudDecMFT ", CLSID_CMSMPEGAudDecMFT,
         MFT_CATEGORY_AUDIO_DECODER},
        {&m2, "Catalogue types", "catalogue video processor CLSID_VideoProcessorMFT ", CLSID_VideoProcessorMFT,
         MFT_CATEGORY_VIDEO_PROCESSOR},
        {&m2, "Catalogue types", "catalogue video effect CLSID_CColorConvertDMO ", CLSID_CColorConvertDMO,
         MFT_CATEGORY_VIDEO_EFFECT},
        {&m2, "Catalogue types", "catalogue audio effect CLSID_CResamplerMediaObject ", CLSID_CResamplerMediaObject,
         MFT_CATEGORY_AUDIO_EFFECT},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.prefix);
        const MftCatalogueEntry* e = entry_for(c.clsid, c.category);
        ASSERT_NE(e, nullptr);
        EXPECT_EQ(e->source, c.clsid ? MftSource::Persistent : MftSource::Packaged);
        EXPECT_EQ(e->inputs, recorded_types(*c.rec, c.section, c.prefix, "in"));
        EXPECT_EQ(e->outputs, recorded_types(*c.rec, c.section, c.prefix, "out"));
        // "... attrs MF_TRANSFORM_FLAGS_Attribute -> 00000000 u32=1" (or "MFT_ENUM_FLAG_SYNCMFT").
        EXPECT_EQ(e->flags, kMftEnumSync);
        // The category attribute row (M0 sections print it per activate).
        auto cat = c.rec->find(c.prefix + "attrs MF_TRANSFORM_CATEGORY_Attribute", c.section);
        ASSERT_TRUE(cat.has_value());
        auto g = guid_of_label(word(cat->rest, "guid"));
        ASSERT_TRUE(g.has_value());
        EXPECT_EQ(*g, c.category);
    }
    // Recorded "schema view64 Preferred[<subtype>]: <clsid>" for every input subtype.
    for (const auto& e : mft_catalogue()) {
        if (e.source != MftSource::Persistent) continue;
        for (const auto& sub : e.preferred_for) {
            bool found = false;
            for (const auto& l : m2.section("Registry schema")) {
                if (l.rfind("schema view64 Preferred[", 0) != 0) continue;
                const usize close = l.find("]: ");
                auto gs = guid_of_label(l.substr(24, close - 24));
                if (!gs || *gs != sub) continue;
                found = true;
                EXPECT_EQ(guid_of_label(l.substr(close + 3)), e.clsid) << l;
            }
            EXPECT_TRUE(found);
        }
    }
    // HEVC: "schema view64 Preferred[MFVideoFormat_HEVC]: absent", no registry key.
    EXPECT_EQ(m2.fact("schema view64 Preferred[MFVideoFormat_HEVC]: "), "absent");
    EXPECT_EQ(m2.fact("schema view64 CLSID_MSH265DecoderMFT key: "), "present=0");
}

TEST_P(MfTransformCatalogue, SeedWritesBothViews) {
    MfRegistry& reg = *mgr.services().registry;
    ASSERT_EQ(seed_inbox_transforms(reg), 0u);
    for (bool view : {false, true}) {
        auto v = mgr.transforms().read_persistent(MFT_CATEGORY_VIDEO_DECODER, view);
        ASSERT_EQ(v.size(), 1u);
        EXPECT_EQ(v[0].clsid, CLSID_CMSH264DecoderMFT);
        EXPECT_EQ(v[0].inputs.size(), 2u);
        EXPECT_EQ(v[0].outputs.size(), 5u);
        EXPECT_EQ(v[0].flags, 0u);
        auto a = mgr.transforms().read_persistent(MFT_CATEGORY_AUDIO_DECODER, view);
        std::vector<MfGuid> got;
        for (const auto& e : a) got.push_back(*e.clsid);
        EXPECT_EQ(got.size(), 3u);
        for (const MfGuid& c : {CLSID_MSAACDecMFT, CLSID_CMP3DecMediaObject, CLSID_CMSMPEGAudDecMFT}) {
            EXPECT_NE(std::find(got.begin(), got.end(), c), got.end());
        }
        EXPECT_EQ(mgr.transforms().read_persistent(MFT_CATEGORY_VIDEO_PROCESSOR, view).size(), 1u);
        EXPECT_EQ(mgr.transforms().read_persistent(MFT_CATEGORY_VIDEO_EFFECT, view).size(), 1u);
        EXPECT_EQ(mgr.transforms().read_persistent(MFT_CATEGORY_AUDIO_EFFECT, view).size(), 1u);
        // Preferred: braced subtype name -> braced CLSID, REG_SZ.
        auto p = reg.query(kMftPreferredKey, mft_guid_braced_text(MFVideoFormat_H264), view);
        ASSERT_TRUE(p.has_value());
        EXPECT_EQ(p->reg_type, kRegSz);
        const auto t = mft_guid_braced_text(CLSID_CMSH264DecoderMFT);
        EXPECT_EQ(mf_reg_sz_text(p->data), std::u16string(t.begin(), t.end()));
        EXPECT_FALSE(reg.query(kMftPreferredKey, mft_guid_braced_text(MFVideoFormat_HEVC), view).has_value());
        // HEVC is not in the registry.
        EXPECT_FALSE(reg.key_exists(std::wstring(kMftTransformsKey) + L"\\" + mft_clsid_key_text(CLSID_MSH265DecoderMFT),
                                    view));
    }
    // ... but it is in the packaged list.
    auto snap = mgr.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, wow32());
    ASSERT_EQ(snap.packaged.size(), 1u);
    EXPECT_FALSE(snap.packaged[0].clsid.has_value());
    EXPECT_EQ(snap.packaged[0].inputs.size(), 2u);
    EXPECT_EQ(snap.packaged[0].outputs.size(), 7u);
    EXPECT_TRUE(mgr.transforms().snapshot(MFT_CATEGORY_AUDIO_DECODER, wow32()).packaged.empty());
}

TEST_P(MfTransformCatalogue, SeedIsIdempotent) {
    MfRegistry& reg = *mgr.services().registry;
    ASSERT_EQ(seed_inbox_transforms(reg), 0u);
    const auto keys = reg.subkeys(kMftTransformsKey, wow32());
    const auto pref = reg.value_names(kMftPreferredKey, wow32());
    const auto cats = reg.subkeys(std::wstring(kMftCategoriesKey) + L"\\" + mft_clsid_key_text(MFT_CATEGORY_AUDIO_DECODER),
                                  wow32());
    ASSERT_EQ(seed_inbox_transforms(reg), 0u);
    EXPECT_EQ(reg.subkeys(kMftTransformsKey, wow32()), keys);
    EXPECT_EQ(reg.value_names(kMftPreferredKey, wow32()), pref);
    EXPECT_EQ(reg.subkeys(std::wstring(kMftCategoriesKey) + L"\\" + mft_clsid_key_text(MFT_CATEGORY_AUDIO_DECODER),
                          wow32()),
              cats);
    usize clsid_keys = 0;
    for (const auto& k : keys) clsid_keys += mft_parse_guid_text(std::wstring_view(k)).has_value() ? 1 : 0;
    EXPECT_EQ(clsid_keys, 7u);    // seven registry-resident built-ins
    EXPECT_EQ(keys.size(), 9u);   // plus Categories and Preferred
    EXPECT_EQ(pref.size(), 6u);   // H264, H264_ES, AAC, ADTS, MP3, MPEG
}

/// Forwards to a registry and counts what would change it.
class CountingMfRegistry final : public MfRegistry {
public:
    explicit CountingMfRegistry(MfRegistry& real) : m_real(real) {}
    usize changes = 0, deletes = 0;
    std::vector<std::wstring> subkeys(std::wstring_view p, bool w) override { return m_real.subkeys(p, w); }
    std::vector<std::wstring> value_names(std::wstring_view p, bool w) override { return m_real.value_names(p, w); }
    bool key_exists(std::wstring_view p, bool w) override { return m_real.key_exists(p, w); }
    std::optional<Value> query(std::wstring_view p, std::wstring_view n, bool w) override {
        return m_real.query(p, n, w);
    }
    u32 set(std::wstring_view p, std::wstring_view n, const Value& v, bool w) override {
        const auto have = m_real.query(p, n, w);
        if (!have || have->reg_type != v.reg_type || have->data != v.data) ++changes;
        return m_real.set(p, n, v, w);
    }
    u32 delete_value(std::wstring_view p, std::wstring_view n, bool w) override {
        ++deletes;
        return m_real.delete_value(p, n, w);
    }
    u32 create_key(std::wstring_view p, bool w) override {
        if (!m_real.key_exists(p, w)) ++changes;
        return m_real.create_key(p, w);
    }
    u32 delete_tree(std::wstring_view p, bool w) override {
        ++deletes;
        return m_real.delete_tree(p, w);
    }
    std::vector<std::wstring> hive_subkeys(MfHive h, std::wstring_view p, bool w) override {
        return m_real.hive_subkeys(h, p, w);
    }
    std::vector<std::wstring> hive_value_names(MfHive h, std::wstring_view p, bool w) override {
        return m_real.hive_value_names(h, p, w);
    }

private:
    MfRegistry& m_real;
};

TEST_P(MfTransformCatalogue, SeedingAgainOnlyRepairsWhatDiffers) {
    MfRegistry& reg = *mgr.services().registry;
    ASSERT_EQ(seed_inbox_transforms(reg), 0u);
    CountingMfRegistry counted(reg);
    ASSERT_EQ(seed_inbox_transforms(counted), 0u);
    EXPECT_EQ(counted.changes, 0u);
    EXPECT_EQ(counted.deletes, 0u);

    // A missing category key, a changed value and a value that does not
    // belong there are each put right.
    const std::wstring entry = std::wstring(kMftTransformsKey) + L"\\" + mft_clsid_key_text(CLSID_CMSH264DecoderMFT);
    const std::wstring category = std::wstring(kMftCategoriesKey) + L"\\" +
                                  mft_clsid_key_text(MFT_CATEGORY_VIDEO_DECODER) + L"\\" +
                                  mft_clsid_key_text(CLSID_CMSH264DecoderMFT);
    const auto original = reg.query(entry, L"", wow32());
    ASSERT_TRUE(original.has_value());
    ASSERT_TRUE(reg.key_exists(category, wow32()));
    ASSERT_EQ(reg.delete_tree(category, wow32()), 0u);
    ASSERT_EQ(seed_inbox_transforms(reg), 0u);
    EXPECT_TRUE(reg.key_exists(category, wow32()));

    ASSERT_EQ(reg.set(entry, L"", MfRegistry::Value{kRegSz, mf_reg_sz(u"other")}, wow32()), 0u);
    ASSERT_EQ(reg.set(entry, L"Extra", MfRegistry::Value{kRegDword, {1, 0, 0, 0}}, wow32()), 0u);
    ASSERT_EQ(seed_inbox_transforms(reg), 0u);
    EXPECT_EQ(reg.query(entry, L"", wow32())->data, original->data);
    EXPECT_FALSE(reg.query(entry, L"Extra", wow32()).has_value());
}

TEST_P(MfTransformCatalogue, HostClassLookup) {
    EXPECT_FALSE(mgr.transforms().host_class(CLSID_CMSH264DecoderMFT).has_value());
    mgr.transforms().register_host_class(CLSID_CMSH264DecoderMFT, [](Marshaler&, const MfGuid&, GuestAddr) { return 0u; });
    EXPECT_TRUE(mgr.transforms().host_class(CLSID_CMSH264DecoderMFT).has_value());
    EXPECT_FALSE(mgr.transforms().packaged_host(u"Vitreo HEVC Video Decoder MFT").has_value());
    mgr.transforms().register_packaged_host(u"Vitreo HEVC Video Decoder MFT",
                                            [](Marshaler&, const MfGuid&, GuestAddr) { return 0u; });
    EXPECT_TRUE(mgr.transforms().packaged_host(u"Vitreo HEVC Video Decoder MFT").has_value());
}

INSTANTIATE_TEST_SUITE_P(Bits, MfTransformCatalogue, ::testing::Bool(), bits_name);

} // namespace
