// MFTEnum / MFTEnumEx / MFTEnum2 / MFGetMFTMerit replayed against
// mf_video_mft_probe / mf_audio_mft_probe "Enumeration" rows and
// mf_m2_registry_probe ("== Enumeration order", "== Enum arguments", "==
// Local registration", "== Plugin control", "== MFGetMFTMerit").
#include "mf_oracle_replay.hpp"
#include "mf_platform_fixture.hpp"
#include "mf_transform_labels.hpp"

#include "winapi/media/mfplat/mf_activate.hpp"
#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/media/mfplat/mf_transform_catalogue.hpp"
#include "winapi/media/mfplat/mf_transform_enum.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"

#include <algorithm>
#include <cstring>
#include <thread>
#include <sstream>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mft;

namespace {

constexpr MfGuid kProbe[6] = {
    mf_guid(0x7a1c0310, 0x5555, 0x4e4e, 0x9f, 0x9f, 1, 2, 3, 4, 5, 0x0a),
    mf_guid(0x7a1c0310, 0x5555, 0x4e4e, 0x9f, 0x9f, 1, 2, 3, 4, 5, 0x0b),
    mf_guid(0x7a1c0310, 0x5555, 0x4e4e, 0x9f, 0x9f, 1, 2, 3, 4, 5, 0x0c),
    mf_guid(0x7a1c0310, 0x5555, 0x4e4e, 0x9f, 0x9f, 1, 2, 3, 4, 5, 0x0d),
    mf_guid(0x7a1c0310, 0x5555, 0x4e4e, 0x9f, 0x9f, 1, 2, 3, 4, 5, 0x0e),
    mf_guid(0x7a1c0310, 0x5555, 0x4e4e, 0x9f, 0x9f, 1, 2, 3, 4, 5, 0x0f),
};

u32 parse_flags(const std::string& text) {
    static const std::pair<const char*, u32> names[] = {
        {"MFT_ENUM_FLAG_SYNCMFT", 0x1}, {"MFT_ENUM_FLAG_ASYNCMFT", 0x2}, {"MFT_ENUM_FLAG_HARDWARE", 0x4},
        {"MFT_ENUM_FLAG_FIELDOFUSE", 0x8}, {"MFT_ENUM_FLAG_LOCALMFT", 0x10}, {"MFT_ENUM_FLAG_TRANSCODE_ONLY", 0x20},
        {"MFT_ENUM_FLAG_SORTANDFILTER", 0x40}, {"MFT_ENUM_FLAG_SORTANDFILTER_APPROVED_ONLY", 0xC0},
    };
    if (text == "0") return 0;
    u32 f = 0;
    std::stringstream ss(text);
    std::string part;
    while (std::getline(ss, part, '|')) {
        bool found = false;
        for (const auto& [n, v] : names) if (part == n) { f |= v; found = true; }
        EXPECT_TRUE(found) << part;
    }
    return f;
}

class MfTransformEnum : public MfPlatformFixture {
protected:
    void SetUp() override {
        MfPlatformFixture::SetUp();
        ASSERT_EQ(seed_inbox_transforms(*mgr.services().registry), 0u);
        h264 = put_bytes(mft_types_to_blob({{MFMediaType_Video, MFVideoFormat_H264}}));
        nv12 = put_bytes(mft_types_to_blob({{MFMediaType_Video, MFVideoFormat_NV12}}));
    }
    Recording m2() const { return Recording::load("mf_m2_registry_probe", is64 ? 64 : 32); }
    winapi::MfTransformEnum& en() { return mgr.transform_enum(); }
    struct Result {
        u32 hr;
        GuestAddr array;
        u32 count;
        std::vector<GuestAddr> acts;
    };
    Result ex(const MfGuid& cat, u32 flags, GuestAddr in, GuestAddr out = 0) {
        const GuestAddr ppp = out_ptr(), pn = alloc(4);
        fill(pn, 4, 0xCC);
        Result r;
        r.hr = en().enum_ex(marshaler, cat, flags, in, out, ppp, pn);
        r.array = untouched_ptr(ppp) ? 0xCCCCCCCCu : static_cast<GuestAddr>(rd_ptr(ppp));
        r.count = rd32(pn);
        if (r.hr == S_OK_HR && r.array != 0 && r.array != 0xCCCCCCCCu) {
            for (u32 i = 0; i < r.count; ++i) r.acts.push_back(static_cast<GuestAddr>(rd_ptr(r.array + i * ptr_size())));
        }
        return r;
    }
    void free_result(const Result& r) {
        for (GuestAddr a : r.acts) (void)release(MfIface::Activate, a);
        if (r.array != 0 && r.array != 0xCCCCCCCCu) mgr.services().task_free(r.array);
    }
    /// The recording's label of one activate: a probe factory, a probe CLSID,
    /// an SDK CLSID name, "GUID_NULL"/"packaged" for a CLSID-less packaged entry.
    std::string label(GuestAddr act, const char* packaged = "GUID_NULL") {
        auto obj = mgr.table().find_as<MfActivateObject>(act);
        if (!obj) return "?";
        const auto& r = obj->registration();
        for (usize i = 0; i < factories.size(); ++i) {
            if (r.class_factory == factories[i]) return std::string("factory-") + static_cast<char>('a' + i);
        }
        if (!r.clsid) return packaged;
        for (int i = 0; i < 6; ++i) if (*r.clsid == kProbe[i]) return std::string("probe-") + static_cast<char>('a' + i);
        for (const auto& e : mft_catalogue()) {
            if (e.clsid == r.clsid) {
                // The catalogue CLSID names as the recordings print them.
                if (*r.clsid == CLSID_CMSH264DecoderMFT) return "CLSID_CMSH264DecoderMFT";
                if (*r.clsid == CLSID_MSAACDecMFT) return "CLSID_MSAACDecMFT";
                if (*r.clsid == CLSID_CMP3DecMediaObject) return "CLSID_CMP3DecMediaObject";
                if (*r.clsid == CLSID_CMSMPEGAudDecMFT) return "CLSID_CMSMPEGAudDecMFT";
                if (*r.clsid == CLSID_VideoProcessorMFT) return "CLSID_VideoProcessorMFT";
                if (*r.clsid == CLSID_CColorConvertDMO) return "CLSID_CColorConvertDMO";
                if (*r.clsid == CLSID_CResamplerMediaObject) return "CLSID_CResamplerMediaObject";
            }
        }
        return "other";
    }
    std::vector<std::string> labels(const Result& r, const char* packaged = "GUID_NULL") {
        std::vector<std::string> l;
        for (GuestAddr a : r.acts) l.push_back(label(a, packaged));
        return l;
    }
    GuestAddr add_factory(u32 flags) {
        auto st = std::make_shared<FakeFactoryState>();
        states.push_back(st);
        const GuestAddr f = make_fake_factory(st);
        factories.push_back(f);
        EXPECT_EQ(mgr.transforms().register_local(marshaler, f, nullptr, MFT_CATEGORY_VIDEO_DECODER,
                                                  put_wstr(u"vitreo probe factory"), flags, 1, h264, 1, nv12),
                  S_OK_HR);
        return f;
    }
    void add_probe(int i, u32 flags) {
        EXPECT_EQ(mgr.transforms().register_local(marshaler, 0, &kProbe[i], MFT_CATEGORY_VIDEO_DECODER,
                                                  put_wstr(u"vitreo probe kind"), flags, 1, h264, 1, nv12),
                  S_OK_HR);
    }
    /// Recorded rows with a "[...]" list, possibly continued on "<name> part N:" rows.
    std::vector<std::string> recorded_list(const Recording& r, const std::string& name) {
        auto row = r.find(name);
        EXPECT_TRUE(row.has_value()) << name;
        if (!row) return {};
        if (row->rest.find('[') != std::string::npos) return expand_list(row->rest);
        std::vector<std::string> all;
        for (int p = 0;; ++p) {
            const std::string prefix = name + " part " + std::to_string(p) + ": ";
            bool found = false;
            for (const auto& sec : {"Enumeration order", "Local registration"}) {
                for (const auto& l : r.section(sec)) {
                    if (l.rfind(prefix, 0) != 0) continue;
                    auto items = expand_list(l.substr(prefix.size()));
                    all.insert(all.end(), items.begin(), items.end());
                    found = true;
                }
            }
            if (!found) break;
        }
        return all;
    }
    GuestAddr h264{0}, nv12{0};
    std::vector<GuestAddr> factories;
    std::vector<std::shared_ptr<FakeFactoryState>> states;
};

TEST_P(MfTransformEnum, RecordedCountsForCatalogue) {
    for (const char* probe : {"mf_video_mft_probe", "mf_audio_mft_probe"}) {
        auto rec = Recording::load(probe, is64 ? 64 : 32);
        const bool video = std::string(probe) == "mf_video_mft_probe";
        const std::string prefix = video ? "video MFTEnumEx(" : "audio MFTEnumEx(";
        usize n = 0;
        for (const auto& row : rec.rows_with_prefix(prefix)) {
            SCOPED_TRACE(row.line);
            const std::string args = row.name.substr(prefix.size(), row.name.size() - prefix.size() - 1);
            const usize comma = args.find(", ");
            auto sub = guid_of_label(args.substr(0, comma));
            ASSERT_TRUE(sub.has_value());
            const u32 flags = parse_flags(args.substr(comma + 2));
            const GuestAddr in = put_bytes(mft_types_to_blob({{video ? MFMediaType_Video : MFMediaType_Audio, *sub}}));
            auto r = ex(video ? MFT_CATEGORY_VIDEO_DECODER : MFT_CATEGORY_AUDIO_DECODER, flags, in);
            EXPECT_EQ(r.hr, row.hr);
            EXPECT_EQ(static_cast<long long>(r.count), field(row.rest, "count").value_or(-1));
            EXPECT_EQ(labels(r), expand_list(row.rest));
            free_result(r);
            ++n;
        }
        EXPECT_GE(n, 40u);
    }
    // "== Catalogue types": "catalogue audio MPEG MFTEnumEx -> 00000000 count=1 [CLSID_CMSMPEGAudDecMFT]"
    auto r = m2();
    const GuestAddr mpeg = put_bytes(mft_types_to_blob({{MFMediaType_Audio, MFAudioFormat_MPEG}}));
    auto mp = ex(MFT_CATEGORY_AUDIO_DECODER, kMftEnumSync | kMftEnumLocal | kMftEnumSortAndFilter, mpeg);
    EXPECT_EQ(labels(mp), expand_list(r.row("catalogue audio MPEG MFTEnumEx").rest));
    free_result(mp);
    auto vp = ex(MFT_CATEGORY_VIDEO_PROCESSOR, kMftEnumSync | kMftEnumLocal | kMftEnumSortAndFilter, 0);
    EXPECT_EQ(labels(vp), expand_list(r.row("catalogue video processor MFTEnumEx").rest));
    free_result(vp);
    // Windows lists four other video effects and one other audio effect; Vitreo's are the catalogue ones.
    auto ve = ex(MFT_CATEGORY_VIDEO_EFFECT, kMftEnumSync | kMftEnumLocal | kMftEnumSortAndFilter, 0);
    EXPECT_EQ(labels(ve), (std::vector<std::string>{"CLSID_CColorConvertDMO"}));
    free_result(ve);
    auto ae = ex(MFT_CATEGORY_AUDIO_EFFECT, kMftEnumSync | kMftEnumLocal | kMftEnumSortAndFilter, 0);
    EXPECT_EQ(labels(ae), (std::vector<std::string>{"CLSID_CResamplerMediaObject"}));
    free_result(ae);
}

TEST_P(MfTransformEnum, UnsortedAndSortedOrder) {
    auto rec = m2();
    for (u32 flags : {0x1u, 0x41u, 0x0u, 0x3fu}) {
        for (bool video : {true, false}) {
            const std::string name = std::string("order ") + (video ? "video" : "audio") + " decoder flags 0x" +
                                     [&] { std::ostringstream o; o << std::hex << flags; return o.str(); }();
            SCOPED_TRACE(name);
            // Restricted to the catalogue: Windows' other decoders are not Vitreo's,
            // and Vitreo packages one video decoder (HEVC) and no audio decoder.
            std::vector<std::string> want;
            bool packaged_seen = false;
            for (const auto& l : recorded_list(rec, name)) {
                if (l == "packaged") {
                    if (video && !packaged_seen) want.push_back(l);
                    packaged_seen = true;
                } else if (l.rfind("CLSID_", 0) == 0) {
                    auto g = guid_of_label(l);
                    if (g && std::any_of(mft_catalogue().begin(), mft_catalogue().end(),
                                         [&](const MftCatalogueEntry& e) { return e.clsid == g; }))
                        want.push_back(l);
                }
            }
            auto r = ex(video ? MFT_CATEGORY_VIDEO_DECODER : MFT_CATEGORY_AUDIO_DECODER, flags, 0);
            EXPECT_EQ(labels(r, "packaged"), want);
            free_result(r);
        }
    }
}

TEST_P(MfTransformEnum, LocalFirstWhenSorted) {
    auto rec = m2();
    add_factory(0);
    add_factory(kMftEnumSync);
    const struct { const char* row; u32 flags; } cases[] = {
        {"local two factories sorted", kMftEnumSync | kMftEnumLocal | kMftEnumSortAndFilter},
        {"local two factories unsorted", kMftEnumSync | kMftEnumLocal},
        {"local two factories flags 0", 0},
        {"local two factories LOCALMFT only", kMftEnumLocal},
        {"local two factories SYNCMFT only", kMftEnumSync},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.row);
        auto r = ex(MFT_CATEGORY_VIDEO_DECODER, c.flags, h264);
        EXPECT_EQ(labels(r), expand_list(rec.row(c.row).rest));
        free_result(r);
    }
    // "local three factories and probe-c sorted / unsorted"
    add_factory(0);
    add_probe(2, 0);
    for (const auto& [row, flags] : {std::pair<const char*, u32>{"local three factories and probe-c sorted",
                                                                 kMftEnumSync | kMftEnumLocal | kMftEnumSortAndFilter},
                                     {"local three factories and probe-c unsorted", kMftEnumSync | kMftEnumLocal}}) {
        SCOPED_TRACE(row);
        auto r = ex(MFT_CATEGORY_VIDEO_DECODER, flags, h264);
        EXPECT_EQ(labels(r), expand_list(rec.row(row).rest));
        free_result(r);
    }
    // mf_video_mft_probe: "with local registration act 0: probe-local / act 1: CLSID_CMSH264DecoderMFT"
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
    add_probe(0, kMftEnumSync);
    auto r = ex(MFT_CATEGORY_VIDEO_DECODER, kMftEnumSync | kMftEnumLocal | kMftEnumSortAndFilter, h264);
    EXPECT_EQ(labels(r), (std::vector<std::string>{"probe-a", "CLSID_CMSH264DecoderMFT"}));
    free_result(r);
    auto v = Recording::load("mf_video_mft_probe", is64 ? 64 : 32);
    auto s = ex(MFT_CATEGORY_VIDEO_DECODER, kMftEnumSync, h264);
    EXPECT_EQ(static_cast<long long>(s.count), std::stoll(v.row("MFTEnumEx(SYNCMFT only) count with local registration").rest));
    free_result(s);
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
}

TEST_P(MfTransformEnum, FlagFiltering) {
    auto rec = m2();
    add_factory(0);
    add_factory(kMftEnumSync);
    const auto replay = [&](const std::string& prefix) {
        usize n = 0;
        for (const auto& row : rec.rows_with_prefix(prefix)) {
            if (row.name.find("MFTEnumEx(") == std::string::npos) continue;
            const usize open = row.name.find('(');
            const u32 flags = parse_flags(row.name.substr(open + 1, row.name.size() - open - 2));
            SCOPED_TRACE(row.name);
            auto r = ex(MFT_CATEGORY_VIDEO_DECODER, flags, h264);
            EXPECT_EQ(labels(r), recorded_list(rec, row.name));
            free_result(r);
            ++n;
        }
        EXPECT_EQ(n, 17u);  // the 17 flag sets the probe replays
    };
    // "local register probe-c MFT_ENUM_FLAG_ASYNCMFT" ... probe-f TRANSCODE_ONLY.
    add_probe(2, kMftEnumAsync);
    add_probe(3, kMftEnumHardware);
    add_probe(4, kMftEnumFieldOfUse);
    add_probe(5, kMftEnumTranscodeOnly);
    replay("local kinds MFTEnumEx(");
    for (int i = 2; i < 6; ++i) EXPECT_EQ(mgr.transforms().unregister_local_by_clsid(marshaler, kProbe[i]), S_OK_HR);
    add_probe(2, kMftEnumAsync | kMftEnumHardware);
    add_probe(3, kMftEnumSync | kMftEnumHardware);
    add_probe(4, kMftEnumSync | kMftEnumFieldOfUse);
    add_probe(5, kMftEnumSync | kMftEnumTranscodeOnly);
    replay("local kinds2 MFTEnumEx(");
    // "local probe-c (ASYNCMFT) MF_TRANSFORM_FLAGS_Attribute -> 00000000 MFT_ENUM_FLAG_ASYNCMFT"
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
}

TEST_P(MfTransformEnum, MeritThenPreferred) {
    MfTransformRegistry::Snapshot s;
    const auto reg = [](MftSource src, u8 tag, std::optional<u32> merit, u64 order) {
        MftRegistration r;
        r.source = src;
        r.category = MFT_CATEGORY_VIDEO_DECODER;
        r.clsid = mf_guid(0x7a1c0600, 0, 0, 0, 0, 0, 0, 0, 0, 0, tag);
        r.inputs = {{MFMediaType_Video, MFVideoFormat_H264}};
        r.merit = merit;
        r.order = order;
        return r;
    };
    s.local.push_back(reg(MftSource::Local, 'L', std::nullopt, 1));
    s.persistent.push_back(reg(MftSource::Persistent, 'A', 5u, 0));
    s.persistent.push_back(reg(MftSource::Persistent, 'B', 9u, 1));
    s.persistent.push_back(reg(MftSource::Persistent, 'D', std::nullopt, 2));
    s.persistent.push_back(reg(MftSource::Persistent, 'C', std::nullopt, 3));
    MfPluginControl pc(mgr.runtime());
    const auto sel = mft_guid_braced_text(MFVideoFormat_H264);
    ASSERT_EQ(pc.set_preferred_clsid(marshaler, kPluginTypeMft, put_wstr(std::u16string(sel.begin(), sel.end())),
                                     put_guid(*s.persistent[3].clsid)),
              S_OK_HR);
    MftEnumQuery q;
    q.category = MFT_CATEGORY_VIDEO_DECODER;
    q.flags = kMftEnumSync | kMftEnumLocal | kMftEnumSortAndFilter;
    q.input = MftTypeInfo{MFMediaType_Video, MFVideoFormat_H264};
    auto out = enumerate_transforms(s, q, pc, MftHardwareGate{});
    std::string order;
    for (const auto& e : out) order.push_back(static_cast<char>(e.clsid->data4[7]));
    EXPECT_EQ(order, "LBACD");
    // Unsorted: no merit or preference order.
    q.flags = kMftEnumSync | kMftEnumLocal;
    order.clear();
    for (const auto& e : enumerate_transforms(s, q, pc, MftHardwareGate{})) order.push_back(static_cast<char>(e.clsid->data4[7]));
    EXPECT_EQ(order, "LABDC");
}

TEST_P(MfTransformEnum, DisabledOnlyFilteredWhenSorting) {
    auto rec = m2();
    ASSERT_EQ(mgr.plugin_control().set_disabled(marshaler, kPluginTypeMft, put_guid(CLSID_CMSH264DecoderMFT), 1), S_OK_HR);
    for (const auto& [row, flags] : {std::pair<const char*, u32>{"plugin disabled MFTEnumEx(H264, SORTANDFILTER)", kMftEnumSortAndFilter},
                                     {"plugin disabled MFTEnumEx(H264, SYNCMFT)", kMftEnumSync},
                                     {"plugin disabled MFTEnumEx(H264, 0)", 0}}) {
        SCOPED_TRACE(row);
        auto r = ex(MFT_CATEGORY_VIDEO_DECODER, flags, h264);
        EXPECT_EQ(labels(r), expand_list(rec.row(row).rest));
        free_result(r);
    }
    const GuestAddr ids = out_ptr(), n = alloc(4);
    EXPECT_EQ(en().enum_clsids(marshaler, MFT_CATEGORY_VIDEO_DECODER, 0, h264, 0, 0, ids, n), S_OK_HR);
    EXPECT_EQ(static_cast<long long>(rd32(n)), std::stoll(rec.row("plugin disabled MFTEnum(legacy, H264) count").rest));
}

TEST_P(MfTransformEnum, HardwareGate) {
    MfRegistry& reg = *mgr.services().registry;
    MftRegistration dec, enc;
    dec.source = enc.source = MftSource::Persistent;
    dec.clsid = kProbe[0];
    enc.clsid = kProbe[1];
    dec.category = MFT_CATEGORY_VIDEO_DECODER;
    enc.category = MFT_CATEGORY_VIDEO_ENCODER;
    dec.name = enc.name = u"hw";
    dec.flags = enc.flags = kMftEnumAsync | kMftEnumHardware;
    ASSERT_EQ(MfTransformRegistry::write_persistent(reg, dec, !is64), 0u);
    ASSERT_EQ(MfTransformRegistry::write_persistent(reg, enc, !is64), 0u);
    auto all = ex(MfGuid{}, kMftEnumHardware, 0);
    EXPECT_EQ(labels(all), (std::vector<std::string>{"probe-a", "probe-b"}));
    free_result(all);
    std::vector<u8> zero(4, 0);
    ASSERT_EQ(reg.set(kMftHardwareKey, L"EnableDecoders", MfRegistry::Value{kRegDword, zero}, !is64), 0u);
    auto gated = ex(MfGuid{}, kMftEnumHardware, 0);
    EXPECT_EQ(labels(gated), (std::vector<std::string>{"probe-b"}));
    free_result(gated);
    // The recorded oracle values: "schema HardwareMFT EnableDecoders: REG_DWORD 1".
    EXPECT_EQ(m2().fact("schema HardwareMFT EnableDecoders: "), "REG_DWORD 1");
}

// Learn MFTEnum2 / MFTEnumEx "Hardware Codecs": hardware codecs may be
// registered under the kernel-streaming categories (ks.h); EnableDecoders
// gates KSCATEGORY_DATADECOMPRESSOR and EnableEncoders KSCATEGORY_DATACOMPRESSOR.
TEST_P(MfTransformEnum, HardwareGateKsCategories) {
    MfRegistry& reg = *mgr.services().registry;
    MftRegistration dec, enc;
    dec.source = enc.source = MftSource::Persistent;
    dec.clsid = kProbe[2];
    enc.clsid = kProbe[3];
    dec.category = KSCATEGORY_DATADECOMPRESSOR;
    enc.category = KSCATEGORY_DATACOMPRESSOR;
    dec.name = enc.name = u"ks hw";
    dec.flags = enc.flags = kMftEnumAsync | kMftEnumHardware;
    ASSERT_EQ(MfTransformRegistry::write_persistent(reg, dec, !is64), 0u);
    ASSERT_EQ(MfTransformRegistry::write_persistent(reg, enc, !is64), 0u);
    const auto found = [&](const MfGuid& cat) {
        auto r = ex(cat, kMftEnumHardware, 0);
        auto l = labels(r);
        free_result(r);
        return l;
    };
    EXPECT_EQ(found(KSCATEGORY_DATADECOMPRESSOR), (std::vector<std::string>{"probe-c"}));
    EXPECT_EQ(found(KSCATEGORY_DATACOMPRESSOR), (std::vector<std::string>{"probe-d"}));
    std::vector<u8> zero(4, 0);
    ASSERT_EQ(reg.set(kMftHardwareKey, L"EnableDecoders", MfRegistry::Value{kRegDword, zero}, !is64), 0u);
    EXPECT_TRUE(found(KSCATEGORY_DATADECOMPRESSOR).empty());
    EXPECT_EQ(found(KSCATEGORY_DATACOMPRESSOR), (std::vector<std::string>{"probe-d"}));
    ASSERT_EQ(reg.set(kMftHardwareKey, L"EnableEncoders", MfRegistry::Value{kRegDword, zero}, !is64), 0u);
    EXPECT_TRUE(found(KSCATEGORY_DATACOMPRESSOR).empty());
}

TEST_P(MfTransformEnum, Enum2AdapterLuid) {
    auto rec = m2();
    const auto attrs_with = [&](std::optional<std::vector<u8>> blob, std::optional<u64> u64v) {
        const GuestAddr out = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::Attributes, out), S_OK_HR);
        const GuestAddr cell = static_cast<GuestAddr>(rd_ptr(out));
        auto obj = mgr.table().find_as<MfAttributeObject>(cell);
        if (blob) obj->attrs.set_blob(marshaler, MFT_ENUM_ADAPTER_LUID, *blob);
        if (u64v) obj->attrs.set_u64(marshaler, MFT_ENUM_ADAPTER_LUID, *u64v);
        return cell;
    };
    const auto run = [&](GuestAddr attrs, u32 flags) {
        const GuestAddr ppp = out_ptr(), pn = alloc(4);
        Result r;
        r.hr = en().enum2(marshaler, MFT_CATEGORY_VIDEO_DECODER, flags, h264, 0, attrs, ppp, pn);
        r.array = untouched_ptr(ppp) ? 0xCCCCCCCCu : static_cast<GuestAddr>(rd_ptr(ppp));
        r.count = rd32(pn);
        if (r.array != 0 && r.array != 0xCCCCCCCCu)
            for (u32 i = 0; i < r.count; ++i) r.acts.push_back(static_cast<GuestAddr>(rd_ptr(r.array + i * ptr_size())));
        return r;
    };
    const auto state = [](const Result& r) {
        return std::string("array=") + (r.array == 0 ? "null" : r.array == 0xCCCCCCCCu ? "untouched" : "set") +
               " count=" + std::to_string(r.count);
    };
    auto a = run(0, kMftEnumSync);
    EXPECT_EQ(a.hr, rec.row("MFTEnum2 NULL attributes").hr);
    EXPECT_EQ(state(a), rec.row("MFTEnum2 NULL attributes").rest);
    free_result(a);
    auto b = run(attrs_with(std::nullopt, std::nullopt), kMftEnumSync);
    EXPECT_EQ(state(b), rec.row("MFTEnum2 empty attributes").rest);
    free_result(b);
    const std::vector<u8> luid = {1, 2, 3, 4, 0, 0, 0, 0};
    for (const auto& [row, flags] : {std::pair<const char*, u32>{"MFTEnum2 adapter LUID with HARDWARE", kMftEnumHardware},
                                     {"MFTEnum2 adapter LUID with HARDWARE|SYNCMFT", kMftEnumHardware | kMftEnumSync},
                                     {"MFTEnum2 unknown LUID with HARDWARE", kMftEnumHardware}}) {
        auto r = run(attrs_with(luid, std::nullopt), flags);
        EXPECT_EQ(r.hr, rec.row(row).hr) << row;
        EXPECT_EQ(state(r), rec.row(row).rest) << row;
    }
    auto four = run(attrs_with(std::vector<u8>{1, 2, 3, 4}, std::nullopt), kMftEnumHardware);
    EXPECT_EQ(state(four), rec.row("MFTEnum2 4-byte LUID blob with HARDWARE").rest);
    auto u = run(attrs_with(std::nullopt, 0x0000000400030201ull), kMftEnumHardware);
    EXPECT_EQ(state(u), rec.row("MFTEnum2 UINT64 LUID with HARDWARE").rest);
    // Learn MFTEnum2: the LUID without MFT_ENUM_FLAG_HARDWARE is E_INVALIDARG
    // (Windows corrupts its heap: "MFTEnum2 adapter LUID without HARDWARE process: exit=c0000374").
    EXPECT_EQ(rec.fact("MFTEnum2 adapter LUID without HARDWARE process: "), "exit=c0000374");
    EXPECT_EQ(run(attrs_with(luid, std::nullopt), kMftEnumSync).hr, 0x80070057u);
    // A registered hardware MFT on that adapter is found.
    MftRegistration hw;
    hw.source = MftSource::Persistent;
    hw.clsid = kProbe[0];
    hw.category = MFT_CATEGORY_VIDEO_DECODER;
    hw.name = u"hw";
    hw.flags = kMftEnumAsync | kMftEnumHardware;
    {
        MfAttributeStore st(mgr.runtime());
        MfAttributeStore::Item it;
        it.key = MFT_ENUM_ADAPTER_LUID;
        it.vt = kVtBlob;
        it.blob = luid;
        st.set(marshaler, it);
        hw.attributes_blob = st.to_blob_bytes();
    }
    ASSERT_EQ(MfTransformRegistry::write_persistent(*mgr.services().registry, hw, !is64), 0u);
    auto found = run(attrs_with(luid, std::nullopt), kMftEnumHardware);
    EXPECT_EQ(found.count, 1u);
    EXPECT_EQ(labels(found), (std::vector<std::string>{"probe-a"}));
    free_result(found);
    auto other = run(attrs_with(std::vector<u8>{9, 9, 9, 9, 0, 0, 0, 0}, std::nullopt), kMftEnumHardware);
    EXPECT_EQ(other.count, 0u);
}

TEST_P(MfTransformEnum, ArgumentRows) {
    auto rec = m2();
    const GuestAddr pn = alloc(4);
    fill(pn, 4, 0xCC);
    EXPECT_EQ(en().enum_ex(marshaler, MFT_CATEGORY_VIDEO_DECODER, kMftEnumSync, h264, 0, 0, pn), rec.row("MFTEnumEx NULL ppp").hr);
    EXPECT_EQ("count=" + std::to_string(rd32(pn)), rec.row("MFTEnumEx NULL ppp").rest);
    EXPECT_EQ(en().enum_ex(marshaler, MFT_CATEGORY_VIDEO_DECODER, kMftEnumSync, h264, 0, 0, 0), rec.row("MFTEnumEx both NULL").hr);
    const GuestAddr bogus = put_bytes(mft_types_to_blob({{MFMediaType_Video, kProbe[0]}}));
    auto nm = ex(MFT_CATEGORY_VIDEO_DECODER, kMftEnumSync, bogus);
    EXPECT_EQ(nm.hr, rec.row("MFTEnumEx no match").hr);
    EXPECT_EQ(std::string("array=") + (nm.array == 0 ? "null" : "set") + " count=" + std::to_string(nm.count),
              rec.row("MFTEnumEx no match").rest);
    // "MFTEnumEx NULL pnum: exception c0000005 array=untouched"
    const GuestAddr ppp = out_ptr();
    (void)en().enum_ex(marshaler, MFT_CATEGORY_VIDEO_DECODER, kMftEnumSync, h264, 0, ppp, 0);
    EXPECT_TRUE(pending_av());
    clear_pending();
    EXPECT_TRUE(untouched_ptr(ppp));
    for (u32 f : {0x80000000u, 0x80000001u, 0x800u, 0x801u, 0x400u, 0x140u, 0x240u, 0x10u, 0x8u, 0x42u}) {
        std::ostringstream name;
        name << "MFTEnumEx(H264, flags 0x" << std::hex << f << ")";
        SCOPED_TRACE(name.str());
        const Row want = rec.row(name.str());
        auto r = ex(MFT_CATEGORY_VIDEO_DECODER, f, h264);
        EXPECT_EQ(r.hr, want.hr);
        EXPECT_EQ(static_cast<long long>(r.count), field(want.rest, "count").value_or(-1));
        EXPECT_EQ(labels(r), expand_list(want.rest));
        free_result(r);
    }
}

TEST_P(MfTransformEnum, LegacyMftEnum) {
    auto rec = m2();
    auto v = Recording::load("mf_video_mft_probe", is64 ? 64 : 32);
    const auto run = [&](u32 flags, GuestAddr in, GuestAddr attrs = 0) {
        const GuestAddr ids = out_ptr(), n = alloc(4);
        fill(n, 4, 0xCC);
        const u32 h = en().enum_clsids(marshaler, MFT_CATEGORY_VIDEO_DECODER, flags, in, 0, attrs, ids, n);
        return std::tuple<u32, GuestAddr, u32>{h, untouched_ptr(ids) ? 0xCCCCCCCCu : static_cast<GuestAddr>(rd_ptr(ids)),
                                               rd32(n)};
    };
    auto [h1, a1, n1] = run(0, h264);
    EXPECT_EQ(h1, v.row("MFTEnum(legacy, H264) count").hr);
    EXPECT_EQ(static_cast<long long>(n1), std::stoll(v.row("MFTEnum(legacy, H264) count").rest));
    MfGuid g;
    ASSERT_TRUE(MfAttributeStore::read_guid(marshaler, a1, g));
    EXPECT_EQ(g, CLSID_CMSH264DecoderMFT);
    EXPECT_EQ(std::get<2>(run(1, h264)), static_cast<u32>(field(rec.row("MFTEnum Flags=1").rest, "count").value_or(-1)));
    EXPECT_EQ(std::get<2>(run(0xFFFFFFFFu, h264)),
              static_cast<u32>(field(rec.row("MFTEnum Flags=0xffffffff").rest, "count").value_or(-1)));
    const GuestAddr bogus = put_bytes(mft_types_to_blob({{MFMediaType_Video, kProbe[0]}}));
    auto [h2, a2, n2] = run(0, bogus);
    EXPECT_EQ(std::string("array=") + (a2 == 0 ? "null" : "set") + " count=" + std::to_string(n2),
              rec.row("MFTEnum no match").rest);
    const GuestAddr n = alloc(4);
    EXPECT_EQ(en().enum_clsids(marshaler, MFT_CATEGORY_VIDEO_DECODER, 0, h264, 0, 0, 0, n), rec.row("MFTEnum NULL ppclsid").hr);
    // HEVC is packaged: "MFTEnum(legacy, HEVC) -> 00000000 count=0 GUID_NULL in list=0".
    const GuestAddr hevc = put_bytes(mft_types_to_blob({{MFMediaType_Video, MFVideoFormat_HEVC}}));
    auto [h3, a3, n3] = run(0, hevc);
    EXPECT_EQ(h3, rec.row("MFTEnum(legacy, HEVC)").hr);
    EXPECT_EQ(static_cast<long long>(n3), field(rec.row("MFTEnum(legacy, HEVC)").rest, "count").value_or(-1));
    // Locals and async entries are not listed: "MFTEnum(legacy, H264) with locals -> 00000000 count=1 probe clsids=0".
    add_probe(0, 0);
    add_probe(2, kMftEnumAsync);
    auto [h4, a4, n4] = run(0, h264);
    EXPECT_EQ(static_cast<long long>(n4), field(rec.row("MFTEnum(legacy, H264) with locals").rest, "count").value_or(-1));
    MftRegistration as;
    as.source = MftSource::Persistent;
    as.clsid = kProbe[1];
    as.category = MFT_CATEGORY_VIDEO_DECODER;
    as.name = u"async";
    as.flags = kMftEnumAsync;
    ASSERT_EQ(MfTransformRegistry::write_persistent(*mgr.services().registry, as, !is64), 0u);
    EXPECT_EQ(std::get<2>(run(0, 0)), 1u);  // only the H.264 decoder is a video decoder in the registry, sync
    // "MFTEnum NULL pc process: exit=c0000374": a fault here.
    (void)en().enum_clsids(marshaler, MFT_CATEGORY_VIDEO_DECODER, 0, h264, 0, 0, out_ptr(), 0);
    EXPECT_TRUE(pending_av());
    clear_pending();
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
}

TEST_P(MfTransformEnum, GetMftMeritRows) {
    auto rec = m2();
    const GuestAddr mft = make_fake({IID_IMFTransform});
    const usize calls0 = fake(mft).calls.size();
    const GuestAddr merit = alloc(4);
    fill(merit, 4, 0xCC);
    const Row h = rec.row("MFGetMFTMerit(H264, 0, NULL)");
    EXPECT_EQ(en().get_mft_merit(marshaler, mft, 0, 0, merit), h.hr);
    EXPECT_EQ("merit=" + std::to_string(rd32(merit)), h.rest);
    const GuestAddr zero = put_bytes(std::vector<u8>(16, 0));
    fill(merit, 4, 0xCC);
    EXPECT_EQ(en().get_mft_merit(marshaler, mft, 16, zero, merit), rec.row("MFGetMFTMerit(H264, 16 zero bytes)").hr);
    EXPECT_EQ(rd32(merit), 0u);
    // "MFGetMFTMerit(probe MFT) -> 8000ffff merit=0 GetAttributes calls=0 other calls=0"
    EXPECT_EQ(en().get_mft_merit(marshaler, mft, 0, 0, merit), rec.row("MFGetMFTMerit(probe MFT)").hr);
    EXPECT_EQ(fake(mft).calls.size(), calls0);
    EXPECT_EQ(en().get_mft_merit(marshaler, mft, 0, 0, 0), rec.row("MFGetMFTMerit(H264, NULL merit)").hr);
    // "MFGetMFTMerit(NULL): exception c0000005 merit=0"
    fill(merit, 4, 0xCC);
    (void)en().get_mft_merit(marshaler, 0, 0, 0, merit);
    EXPECT_TRUE(pending_av());
    clear_pending();
    EXPECT_EQ(rd32(merit), 0u);
}

TEST_P(MfTransformEnum, CategoryWildcard) {
    auto rec = m2();
    add_probe(0, kMftEnumSync);
    // "match category GUID_NULL in Video/H264: found probe-a=1": GUID_NULL is every category.
    auto all = ex(MfGuid{}, kMftEnumSync | kMftEnumLocal, h264);
    EXPECT_EQ(labels(all), (std::vector<std::string>{"probe-a", "CLSID_CMSH264DecoderMFT"}));
    EXPECT_NE(rec.fact("match category GUID_NULL in Video/H264: ").find("found probe-a=1"), std::string::npos);
    free_result(all);
    // "match unknown category in Video/H264: found probe-a=0 count=0"
    auto none = ex(mf_guid(0x7a1c0311, 0x5555, 0x4e4e, 0x9f, 0x9f, 1, 2, 3, 4, 5, 0x01), kMftEnumSync | kMftEnumLocal, h264);
    EXPECT_EQ("found probe-a=0 count=" + std::to_string(none.count), rec.fact("match unknown category in Video/H264: "));
    free_result(none);
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
}

TEST_P(MfTransformEnum, PreferredAndPolicyLists) {
    auto rec = m2();
    add_probe(0, kMftEnumSync);  // "plugin register local probe-a -> 00000000"
    const auto sel = mft_guid_braced_text(MFVideoFormat_H264);
    ASSERT_EQ(mgr.plugin_control().set_preferred_clsid(marshaler, kPluginTypeMft, put_wstr(std::u16string(sel.begin(), sel.end())),
                                                       put_guid(kProbe[0])),
              S_OK_HR);
    for (const auto& [row, flags] : {std::pair<const char*, u32>{"plugin preferred probe-a SYNCMFT|LOCALMFT|SORTANDFILTER",
                                                                 kMftEnumSync | kMftEnumLocal | kMftEnumSortAndFilter},
                                     {"plugin preferred probe-a SYNCMFT|LOCALMFT", kMftEnumSync | kMftEnumLocal}}) {
        auto r = ex(MFT_CATEGORY_VIDEO_DECODER, flags, h264);
        EXPECT_EQ(labels(r), expand_list(rec.row(row).rest)) << row;
        free_result(r);
    }
    // "plugin policy N ..." lists: no policy removes the local or the in-box decoder.
    for (u32 policy = 0; policy < 4; ++policy) {
        (void)mgr.plugin_control().set_policy(policy);
        for (const auto& [suffix, flags] : {std::pair<const char*, u32>{"SYNCMFT|LOCALMFT|SORTANDFILTER",
                                                                        kMftEnumSync | kMftEnumLocal | kMftEnumSortAndFilter},
                                            {"SORTANDFILTER_APPROVED_ONLY|LOCALMFT", kMftEnumApprovedOnly | kMftEnumLocal},
                                            {"SORTANDFILTER_WEB_ONLY|LOCALMFT", kMftEnumWebOnly | kMftEnumLocal}}) {
            const std::string row = "plugin policy " + std::to_string(policy) + " " + suffix;
            auto r = ex(MFT_CATEGORY_VIDEO_DECODER, flags, h264);
            EXPECT_EQ(labels(r), expand_list(rec.row(row).rest)) << row;
            free_result(r);
        }
    }
    EXPECT_EQ(mgr.transforms().unregister_local(marshaler, 0), S_OK_HR);
}

// Review fix: enumeration takes its class-factory references while the
// registry still holds its own, so an MFTUnregisterLocal racing an
// MFTEnumEx(LOCALMFT) + ActivateObject never frees the factory under it.
// Each factory is registered, released by the "app" (the registry holds the
// only reference) and unregistered while another thread enumerates and
// activates; no factory may receive a call after its last Release.
TEST_P(MfTransformEnum, UnregisterLocalRacingEnumerateAndActivate) {
    constexpr int kFactories = 300;
    auto st = std::make_shared<FakeFactoryState>();
    st->instance_iids = {IID_IMFTransform};
    const GuestAddr name = put_wstr(u"vitreo race factory");
    const GuestAddr riid = put_guid(IID_IMFTransform);
    const GuestAddr ppp = out_ptr(), pn = alloc(4), obj_out = out_ptr();
    std::vector<GuestAddr> made(kFactories);
    for (auto& f : made) f = make_fake_factory(st);
    std::atomic<bool> stop{false};
    std::atomic<u32> activated{0};
    std::atomic<u64> passes{0};
    std::thread enumerator([&] {
        cpu::CpuState c;
        init_cpu(c, 30);
        Marshaler tm(memory);
        tm.attach_cpu(c);
        while (!stop.load()) {
            passes.fetch_add(1);
            if (en().enum_ex(tm, MFT_CATEGORY_VIDEO_DECODER, kMftEnumSync | kMftEnumLocal, h264, 0, ppp, pn) != S_OK_HR)
                continue;
            const u32 n = tm.read_u32(pn).value();
            const GuestAddr arr = static_cast<GuestAddr>(tm.read_ptr(ppp).value());
            for (u32 i = 0; i < n; ++i) {
                const GuestAddr act = static_cast<GuestAddr>(tm.read_ptr(arr + i * (is64 ? 8 : 4)).value());
                const u64 args[3] = {act, riid, obj_out};
                if (call_own_cell(act, 33, args, 3, is64) == S_OK_HR) {
                    activated.fetch_add(1);
                    (void)mgr.runtime().release(tm, static_cast<GuestAddr>(tm.read_ptr(obj_out).value()));
                }
                (void)mgr.table().release(tm, act);
            }
            if (arr != 0) mgr.services().task_free(arr);
        }
    });
    {
        cpu::CpuState c;
        init_cpu(c, 31);
        Marshaler tm(memory);
        tm.attach_cpu(c);
        for (GuestAddr f : made) {
            ASSERT_EQ(mgr.transforms().register_local(tm, f, nullptr, MFT_CATEGORY_VIDEO_DECODER, name, 0, 1, h264, 1,
                                                      nv12),
                      S_OK_HR);
            const u64 p0 = passes.load();
            EXPECT_GE(mgr.runtime().release(tm, f), 1u);  // the app's reference; the registry's (and any activate's) remain
            // Unregister while an enumeration that began after the
            // registration is under way (bounded wait).
            (void)eventually([&] { return passes.load() > p0; }, 200);
            EXPECT_EQ(mgr.transforms().unregister_local(tm, f), S_OK_HR);
        }
    }
    stop = true;
    enumerator.join();
    EXPECT_TRUE(mgr.transforms().snapshot(MFT_CATEGORY_VIDEO_DECODER, !is64).local.empty());
    for (GuestAddr f : made) {
        EXPECT_EQ(fake_calls_after_free(f), 0u) << std::hex << f;
        EXPECT_EQ(fake_refs(f), 0u) << std::hex << f;  // every reference taken was given back
    }
    // The race must actually have been exercised.
    EXPECT_GT(activated.load(), 0u);
}

INSTANTIATE_TEST_SUITE_P(Bits, MfTransformEnum, ::testing::Bool(), bits_name);

} // namespace
