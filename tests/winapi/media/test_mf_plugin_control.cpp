// MFGetPluginControl and IMFPluginControl2 against mf_m2_registry_probe "==
// Plugin control" / "== Deferred faulting calls".
#include "mf_oracle_replay.hpp"
#include "mf_platform_fixture.hpp"

#include "winapi/media/mfplat/mf_plugin_control.hpp"
#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/media/mfplat/mf_transform_catalogue.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mft;

namespace {

constexpr MfGuid kProbeA = mf_guid(0x7a1c0310, 0x5555, 0x4e4e, 0x9f, 0x9f, 1, 2, 3, 4, 5, 0x0a);

class MfPluginControlTest : public MfPlatformFixture {
protected:
    void SetUp() override {
        MfPlatformFixture::SetUp();
        ASSERT_EQ(seed_inbox_transforms(*mgr.services().registry), 0u);
        const GuestAddr out = out_ptr();
        ASSERT_EQ(mgr.plugin_control().get_object(marshaler, out), S_OK_HR);
        pc = static_cast<GuestAddr>(rd_ptr(out));
        const auto up = mft_guid_braced_text(MFVideoFormat_H264);
        h264_upper = put_wstr(std::u16string(up.begin(), up.end()));
        std::u16string lo(up.begin(), up.end());
        for (auto& c : lo) if (c >= u'A' && c <= u'F') c = static_cast<char16_t>(c - u'A' + u'a');
        h264_lower = put_wstr(lo);
        h264_bare = put_wstr(lo.substr(1, 36));
        unknown = put_wstr(u"{7A1C0310-5555-4E4E-9F9F-01020304050B}");
        probe_a = put_guid(kProbeA);
        h264_clsid = put_guid(CLSID_CMSH264DecoderMFT);
    }
    Recording rec() const { return Recording::load("mf_m2_registry_probe", is64 ? 64 : 32); }
    u32 call(u32 slot, std::vector<u64> args) { return hr(MfIface::PluginControl, pc, slot, std::move(args)); }
    MfGuid guid_at(GuestAddr at) {
        MfGuid g;
        EXPECT_TRUE(MfAttributeStore::read_guid(marshaler, at, g));
        return g;
    }
    GuestAddr guid_out() {
        const GuestAddr p = put_guid(kProbeA);  // prefilled like the probe ("-> 80070490 probe-a")
        return p;
    }
    GuestAddr pc{0}, h264_upper{0}, h264_lower{0}, h264_bare{0}, unknown{0}, probe_a{0}, h264_clsid{0};
};

TEST_P(MfPluginControlTest, SingletonPerProcess) {
    auto r = rec();
    const GuestAddr out = out_ptr();
    EXPECT_EQ(mgr.plugin_control().get_object(marshaler, out), r.row("MFGetPluginControl").hr);
    EXPECT_EQ(static_cast<GuestAddr>(rd_ptr(out)), pc);  // "MFGetPluginControl twice: same"
    EXPECT_EQ(r.fact("MFGetPluginControl twice: "), "same");
    EXPECT_EQ(qi(MfIface::PluginControl, pc, IID_IMFPluginControl2).first, r.row("plugin QI IMFPluginControl2").hr);
    EXPECT_EQ(qi(MfIface::PluginControl, pc, IID_IMFPluginControl).first, S_OK_HR);
    EXPECT_EQ(mgr.plugin_control().get_object(marshaler, 0), r.row("MFGetPluginControl(NULL)").hr);
    // Every guest reference released: the process-wide object stays.
    while (release(MfIface::PluginControl, pc) > 1) {}
    EXPECT_TRUE(mgr.table().find(pc).has_value());
}

TEST_P(MfPluginControlTest, SeededFromRegistry) {
    auto r = rec();
    // "plugin GetPreferredClsid(MFT, H264 upper braces) -> 00000000 CLSID_CMSH264DecoderMFT"
    GuestAddr out = guid_out();
    EXPECT_EQ(call(3, {kPluginTypeMft, h264_upper, out}), r.row("plugin GetPreferredClsid(MFT, H264 upper braces)").hr);
    EXPECT_EQ(guid_at(out), CLSID_CMSH264DecoderMFT);
    out = guid_out();
    EXPECT_EQ(call(3, {kPluginTypeMft, h264_lower, out}), r.row("plugin GetPreferredClsid(MFT, H264 lower braces)").hr);
    EXPECT_EQ(guid_at(out), CLSID_CMSH264DecoderMFT);
    out = guid_out();
    EXPECT_EQ(call(3, {kPluginTypeMft, h264_bare, out}), r.row("plugin GetPreferredClsid(MFT, H264 no braces)").hr);
    out = guid_out();
    const Row unk = r.row("plugin GetPreferredClsid(MFT, unknown selector)");
    EXPECT_EQ(call(3, {kPluginTypeMft, unknown, out}), unk.hr);
    EXPECT_EQ(unk.rest, "probe-a");  // untouched
    EXPECT_EQ(guid_at(out), kProbeA);
    EXPECT_EQ(call(3, {7, h264_upper, guid_out()}), r.row("plugin GetPreferredClsid(type 7)").hr);
    EXPECT_EQ(call(3, {kPluginTypeMft, 0, guid_out()}), r.row("plugin GetPreferredClsid(MFT, NULL selector)").hr);
    EXPECT_EQ(call(3, {kPluginTypeMft, h264_upper, 0}), r.row("plugin GetPreferredClsid(MFT, H264, NULL out)").hr);
}

TEST_P(MfPluginControlTest, MethodResultsMatchRecording) {
    auto r = rec();
    // GetPreferredClsidByIndex: Vitreo's seeded list (6 decoder entries), then the recorded terminal.
    const auto terminal = [&](u32 type) {
        u32 i = 0;
        for (;; ++i) {
            const GuestAddr sel = out_ptr(), cl = alloc(16);
            const u32 h = call(4, {type, i, sel, cl});
            if (h != S_OK_HR) return std::pair<u32, u32>{i, h};
            mgr.services().task_free(static_cast<GuestAddr>(rd_ptr(sel)));
        }
    };
    auto [n0, t0] = terminal(kPluginTypeMft);
    EXPECT_EQ(n0, 6u);
    EXPECT_EQ(t0, 0x80070103u);  // "plugin GetPreferredClsidByIndex(MF_Plugin_Type_MFT) count=66 terminal -> 80070103"
    EXPECT_NE(r.fact("plugin GetPreferredClsidByIndex(MF_Plugin_Type_MFT) ").find("terminal -> 80070103"), std::string::npos);
    auto [n2, t2] = terminal(kPluginTypeMftMatchOutputType);
    EXPECT_EQ(n2, 0u);  // no encoders registered yet
    EXPECT_EQ(t2, 0x80070103u);
    EXPECT_EQ(call(4, {7, 0, out_ptr(), alloc(16)}), 0x80070057u);  // "GetPreferredClsidByIndex(7) ... terminal -> 80070057"
    // "plugin GetPreferredClsidByIndex NULL clsid -> 00000000 selector=set"
    const GuestAddr sel = out_ptr();
    EXPECT_EQ(call(4, {kPluginTypeMft, 0, sel, 0}), r.row("plugin GetPreferredClsidByIndex NULL clsid").hr);
    EXPECT_NE(rd_ptr(sel), 0u);
    // "plugin GetPreferredClsidByIndex NULL selector: exception c0000005"
    (void)call(4, {kPluginTypeMft, 0, 0, alloc(16)});
    EXPECT_TRUE(pending_av());
    clear_pending();

    // Disabled list.
    EXPECT_EQ(call(7, {kPluginTypeMft, 0, alloc(16)}), 0x80070103u);  // "GetDisabledByIndex(MFT) count=0 terminal -> 80070103"
    EXPECT_EQ(call(7, {7, 0, alloc(16)}), r.row("plugin GetDisabledByIndex(type 7)").hr);
    EXPECT_EQ(call(7, {kPluginTypeMft, 0, 0}), r.row("plugin GetDisabledByIndex NULL out").hr);
    EXPECT_EQ(call(6, {kPluginTypeMft, h264_clsid}), r.row("plugin IsDisabled(MFT, H264)").hr);
    EXPECT_EQ(call(6, {7, h264_clsid}), r.row("plugin IsDisabled(type 7, H264)").hr);
    EXPECT_EQ(call(8, {kPluginTypeMft, h264_clsid, 1}), r.row("plugin SetDisabled(MFT, H264, TRUE)").hr);
    EXPECT_EQ(call(6, {kPluginTypeMft, h264_clsid}), r.row("plugin IsDisabled after SetDisabled").hr);
    const GuestAddr d0 = alloc(16);
    EXPECT_EQ(call(7, {kPluginTypeMft, 0, d0}), r.row("plugin GetDisabledByIndex(MFT, 0) after SetDisabled").hr);
    EXPECT_EQ(guid_at(d0), CLSID_CMSH264DecoderMFT);
    EXPECT_EQ(call(8, {kPluginTypeMft, h264_clsid, 1}), r.row("plugin SetDisabled twice").hr);
    EXPECT_EQ(call(7, {kPluginTypeMft, 1, alloc(16)}), 0x80070103u);  // "count after SetDisabled twice: 1"
    EXPECT_EQ(r.fact("plugin GetDisabledByIndex(MFT) count after SetDisabled twice: "), "1");
    EXPECT_EQ(call(8, {kPluginTypeMft, h264_clsid, 0}), r.row("plugin SetDisabled(MFT, H264, FALSE) restore").hr);
    EXPECT_EQ(call(8, {kPluginTypeMft, h264_clsid, 0}), r.row("plugin SetDisabled FALSE twice").hr);
    EXPECT_EQ(call(6, {kPluginTypeMft, h264_clsid}), r.row("plugin IsDisabled after restore").hr);
    EXPECT_EQ(call(8, {kPluginTypeMft, probe_a, 0}), r.row("plugin SetDisabled(MFT, never disabled, FALSE)").hr);
    EXPECT_EQ(call(8, {7, h264_clsid, 1}), r.row("plugin SetDisabled(type 7)").hr);

    // Preferred list changes.
    EXPECT_EQ(call(5, {kPluginTypeMft, h264_upper, probe_a}), r.row("plugin SetPreferredClsid(MFT, H264, probe-a)").hr);
    GuestAddr out = guid_out();
    EXPECT_EQ(call(3, {kPluginTypeMft, h264_lower, out}),
              r.row("plugin GetPreferredClsid after SetPreferredClsid (lower selector)").hr);
    EXPECT_EQ(guid_at(out), kProbeA);
    EXPECT_EQ(call(5, {kPluginTypeMft, h264_upper, 0}), r.row("plugin SetPreferredClsid(MFT, H264, NULL)").hr);
    EXPECT_EQ(call(3, {kPluginTypeMft, h264_upper, guid_out()}), r.row("plugin GetPreferredClsid after NULL").hr);
    EXPECT_EQ(call(5, {kPluginTypeMft, h264_upper, 0}), r.row("plugin SetPreferredClsid(NULL) twice").hr);
    EXPECT_EQ(call(5, {7, h264_upper, probe_a}), r.row("plugin SetPreferredClsid(type 7)").hr);
    EXPECT_EQ(call(5, {kPluginTypeMft, h264_upper, h264_clsid}), r.row("plugin SetPreferredClsid restore").hr);
    out = guid_out();
    EXPECT_EQ(call(3, {kPluginTypeMft, h264_upper, out}), r.row("plugin GetPreferredClsid after restore").hr);
    EXPECT_EQ(guid_at(out), CLSID_CMSH264DecoderMFT);
    EXPECT_EQ(call(5, {kPluginTypeMft, 0, probe_a}), r.row("plugin SetPreferredClsid NULL selector").hr);
}

TEST_P(MfPluginControlTest, PolicySequencesMatchRecording) {
    auto r = rec();
    // Each recorded "policy sequence a,b" ran in a fresh process.
    const std::vector<std::vector<u32>> seqs = {{0}, {1, 0}, {1, 2}, {2, 1}, {3, 0}, {4}, {4, 0}, {1, 1}, {2, 3}};
    for (const auto& seq : seqs) {
        MfPluginControl fresh(mgr.runtime());
        std::string name = "policy sequence ";
        for (usize i = 0; i < seq.size(); ++i) name += (i ? "," : "") + std::to_string(seq[i]);
        for (usize i = 0; i < seq.size(); ++i) {
            const std::string row = name + " step " + std::to_string(i) + " SetPolicy(" + std::to_string(seq[i]) + ")";
            EXPECT_EQ(fresh.set_policy(seq[i]), r.row(row).hr) << row;
        }
    }
    // The main-process sequence 0,1,2,3,4,0.
    EXPECT_EQ(call(9, {0}), r.row("plugin SetPolicy(0)").hr);
    EXPECT_EQ(call(9, {1}), r.row("plugin SetPolicy(1)").hr);
    EXPECT_EQ(call(9, {2}), r.row("plugin SetPolicy(2)").hr);
    EXPECT_EQ(call(9, {3}), r.row("plugin SetPolicy(3)").hr);
    EXPECT_EQ(call(9, {4}), r.row("plugin SetPolicy(4)").hr);
    EXPECT_EQ(call(9, {0}), r.row("plugin SetPolicy(USE_ALL_PLUGINS) restore").hr);
    EXPECT_EQ(mgr.plugin_control().policy(), 3u);
}

TEST_P(MfPluginControlTest, ChangesStayInProcess) {
    MfRegistry& reg = *mgr.services().registry;
    const auto before = reg.query(kMftPreferredKey, mft_guid_braced_text(MFVideoFormat_H264), !is64);
    ASSERT_TRUE(before.has_value());
    EXPECT_EQ(call(5, {kPluginTypeMft, h264_upper, probe_a}), S_OK_HR);
    EXPECT_EQ(call(8, {kPluginTypeMft, h264_clsid, 1}), S_OK_HR);
    // "plugin registry: unchanged=1"
    EXPECT_EQ(rec().fact("plugin registry: "), "unchanged=1");
    const auto after = reg.query(kMftPreferredKey, mft_guid_braced_text(MFVideoFormat_H264), !is64);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->data, before->data);
    EXPECT_EQ(reg.value_names(kMftPreferredKey, !is64).size(), 6u);
    // "plugin after MFShutdown+MFStartup: object same disabled persists=1"
    ASSERT_EQ(mgr.startup(0x00020070u), S_OK_HR);
    ASSERT_EQ(mgr.shutdown(marshaler), S_OK_HR);
    ASSERT_EQ(mgr.startup(0x00020070u), S_OK_HR);
    EXPECT_EQ(rec().fact("plugin after MFShutdown+MFStartup: "), "object same disabled persists=1");
    EXPECT_TRUE(mgr.plugin_control().disabled(kPluginTypeMft, CLSID_CMSH264DecoderMFT));
    const GuestAddr out = out_ptr();
    ASSERT_EQ(mgr.plugin_control().get_object(marshaler, out), S_OK_HR);
    EXPECT_EQ(static_cast<GuestAddr>(rd_ptr(out)), pc);
}

TEST_P(MfPluginControlTest, ByIndexAllocatesSelector) {
    const usize live0 = task_live.size();
    const GuestAddr sel = out_ptr(), cl = alloc(16);
    ASSERT_EQ(call(4, {kPluginTypeMft, 0, sel, cl}), S_OK_HR);
    EXPECT_EQ(task_live.size(), live0 + 1);
    const GuestAddr s = static_cast<GuestAddr>(rd_ptr(sel));
    EXPECT_EQ(task_live.count(s), 1u);
    // The selector is the registry value name, braced (recorded "selector braces=1").
    EXPECT_EQ(rd32(s) & 0xFFFFu, static_cast<u32>(u'{'));
    auto c = mgr.plugin_control().preferred(kPluginTypeMft, mf_reg_sz_text(read_bytes(s, 78)));
    ASSERT_TRUE(c.has_value());
    EXPECT_EQ(*c, guid_at(cl));
    mgr.services().task_free(s);
}

INSTANTIATE_TEST_SUITE_P(Bits, MfPluginControlTest, ::testing::Bool(), bits_name);

} // namespace
