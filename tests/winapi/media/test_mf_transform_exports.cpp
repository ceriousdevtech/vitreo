// The staged transform-registration export table
// (create_mfplat_transform_exports). Each entry's x86 stdcall byte count must
// equal the SDK import library's (mf_export_table.inc); calls through the
// table read their arguments per ABI (a CLSID/GUID by value in four x86
// slots, by reference on x64; REFGUIDs as pointers on both).
#include "mf_oracle_replay.hpp"
#include "mf_platform_fixture.hpp"

#include "winapi/media/mfplat/mf_transform_catalogue.hpp"
#include "winapi/media/mfplat/mf_transform_exports.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"

#include <cstring>
#include <map>
#include <set>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mft;

namespace {

struct TableEntry {
    const char* dll;
    const char* name;
    u16 bytes;
};
#define HRESULT 0
#define BOOL 0
#define PTR 0
#define VOID 0
#define I64 0
#define MF_EXPORT(dll, name, bytes, kind) TableEntry{dll, name, bytes},
const TableEntry kTable[] = {
#include "winapi/media/mfplat/mf_export_table.inc"
};
#undef MF_EXPORT
#undef HRESULT
#undef BOOL
#undef PTR
#undef VOID
#undef I64

constexpr MfGuid kProbeA = mf_guid(0x7a1c0310, 0x5555, 0x4e4e, 0x9f, 0x9f, 1, 2, 3, 4, 5, 0x0a);

class MfTransformExports : public MfPlatformFixture {
protected:
    void SetUp() override {
        MfPlatformFixture::SetUp();
        tx = create_mfplat_transform_exports(mgr);
        for (usize i = 0; i < tx.entries.size(); ++i) tx_index[tx.entries[i].name] = i;
        h264 = put_bytes(mft_types_to_blob({{MFMediaType_Video, MFVideoFormat_H264}}));
        nv12 = put_bytes(mft_types_to_blob({{MFMediaType_Video, MFVideoFormat_NV12}}));
    }
    u32 call_tx(const std::string& name, const std::vector<u64>& args) {
        auto it = tx_index.find(name);
        EXPECT_NE(it, tx_index.end()) << name;
        if (it == tx_index.end()) return 0xDEADBEEF;
        cpu.pending_raise.active = false;
        place_args_on(cpu, args);
        tx.entries[it->second].handler(marshaler);
        return static_cast<u32>(cpu.gpr.rax);
    }
    void push_guid(std::vector<u64>& args, const MfGuid& g) {
        if (is64) { args.push_back(put_guid(g)); return; }
        u32 d[4];
        std::memcpy(d, &g, 16);
        for (u32 v : d) args.push_back(v);
    }
    DllExports tx;
    std::map<std::string, usize> tx_index;
    GuestAddr h264{0}, nv12{0};
};

TEST_P(MfTransformExports, SlotCountsMatchImportTable) {
    std::map<std::string, u16> table;
    for (const auto& e : kTable) {
        if (std::string(e.dll) == "mfplat.dll") table[e.name] = e.bytes;
    }
    const std::set<std::string> want = {"MFTRegister", "MFTUnregister", "MFTRegisterLocal", "MFTRegisterLocalByCLSID",
                                        "MFTUnregisterLocal", "MFTUnregisterLocalByCLSID", "MFTEnum", "MFTEnumEx",
                                        "MFTEnum2", "MFTGetInfo", "MFCreateTransformActivate", "MFGetPluginControl",
                                        "MFGetMFTMerit"};
    std::set<std::string> seen;
    for (const auto& e : tx.entries) {
        EXPECT_TRUE(seen.insert(e.name).second) << "duplicate " << e.name;
        auto it = table.find(e.name);
        ASSERT_NE(it, table.end()) << e.name;
        EXPECT_EQ(e.stdcall_bytes, it->second) << e.name;
        EXPECT_FALSE(e.internal);
    }
    EXPECT_EQ(seen, want);
    // The plan's list: 60, 16, 32, 32, 4, 16, 40, 36, 40, 40, 4, 4, 16.
    EXPECT_EQ(table["MFTRegister"], 60u);
    EXPECT_EQ(table["MFTEnumEx"], 36u);
}

TEST_P(MfTransformExports, RegisterLocalEnumActivateThroughExports) {
    auto st = std::make_shared<FakeFactoryState>();
    st->instance_iids = {IID_IMFTransform};
    const GuestAddr fa = make_fake_factory(st);
    const GuestAddr cat = put_guid(MFT_CATEGORY_VIDEO_DECODER);
    const GuestAddr name = put_wstr(u"vitreo probe factory a");
    ASSERT_EQ(call_tx("MFTRegisterLocal", {fa, cat, name, 0, 1, h264, 1, nv12}), S_OK_HR);
    const GuestAddr clsid = put_guid(kProbeA);
    ASSERT_EQ(call_tx("MFTRegisterLocalByCLSID", {clsid, cat, name, 0, 1, h264, 1, nv12}), S_OK_HR);
    std::vector<u64> args;
    push_guid(args, MFT_CATEGORY_VIDEO_DECODER);
    const GuestAddr ppp = out_ptr(), pn = alloc(4);
    args.insert(args.end(), {kMftEnumSync | kMftEnumLocal | kMftEnumSortAndFilter, h264, 0, ppp, pn});
    ASSERT_EQ(call_tx("MFTEnumEx", args), S_OK_HR);
    ASSERT_EQ(rd32(pn), 2u);
    const GuestAddr arr = static_cast<GuestAddr>(rd_ptr(ppp));
    const GuestAddr act0 = static_cast<GuestAddr>(rd_ptr(arr));
    const GuestAddr act1 = static_cast<GuestAddr>(rd_ptr(arr + ptr_size()));
    const GuestAddr out = out_ptr();
    EXPECT_EQ(hr(MfIface::Activate, act0, 33, {put_guid(IID_IMFTransform), out}), S_OK_HR);
    EXPECT_EQ(st->create_calls.load(), 1u);
    (void)mgr.runtime().release(marshaler, static_cast<GuestAddr>(rd_ptr(out)));
    (void)release(MfIface::Activate, act0);
    (void)release(MfIface::Activate, act1);
    // "MFTRegisterLocalByCLSID(NULL clsid): exception c0000005"
    (void)call_tx("MFTRegisterLocalByCLSID", {0, cat, name, 0, 0, 0, 0, 0});
    EXPECT_TRUE(pending_av());
    clear_pending();
    std::vector<u64> un;
    push_guid(un, kProbeA);
    EXPECT_EQ(call_tx("MFTUnregisterLocalByCLSID", un), S_OK_HR);
    EXPECT_EQ(call_tx("MFTUnregisterLocalByCLSID", un), 0x80070490u);
    EXPECT_EQ(call_tx("MFTUnregisterLocal", {fa}), S_OK_HR);
    EXPECT_EQ(fake_refs(fa), 1u);
}

TEST_P(MfTransformExports, EnumExArrayUsesGuestPointerSize) {
    ASSERT_EQ(seed_inbox_transforms(*mgr.services().registry), 0u);
    std::vector<u64> args;
    push_guid(args, MFT_CATEGORY_AUDIO_DECODER);
    const GuestAddr ppp = out_ptr(), pn = alloc(4);
    args.insert(args.end(), {kMftEnumSync, 0, 0, ppp, pn});
    ASSERT_EQ(call_tx("MFTEnumEx", args), S_OK_HR);
    ASSERT_EQ(rd32(pn), 3u);
    const GuestAddr arr = static_cast<GuestAddr>(rd_ptr(ppp));
    // Learn MFTEnumEx: an array of IMFActivate pointers: 4-byte slots on x86, 8 on x64.
    for (u32 i = 0; i < 3; ++i) {
        const GuestAddr a = static_cast<GuestAddr>(rd_ptr(arr + i * ptr_size()));
        EXPECT_TRUE(mgr.table().find_as<MfAttributeObject>(a) != nullptr) << i;
        (void)release(MfIface::Activate, a);
    }
    EXPECT_EQ(task_live.count(arr), 1u);
    // MFTEnum: CLSIDs, 16 bytes each on both ABIs.
    std::vector<u64> la;
    push_guid(la, MFT_CATEGORY_AUDIO_DECODER);
    const GuestAddr ids = out_ptr(), n = alloc(4);
    la.insert(la.end(), {0, 0, 0, 0, ids, n});
    ASSERT_EQ(call_tx("MFTEnum", la), S_OK_HR);
    EXPECT_EQ(rd32(n), 3u);
    MfGuid g;
    ASSERT_TRUE(MfAttributeStore::read_guid(marshaler, static_cast<GuestAddr>(rd_ptr(ids)) + 16, g));
    EXPECT_EQ(g, CLSID_CMSMPEGAudDecMFT);  // registry order: AAC, MPEG audio, MP3
}

TEST_P(MfTransformExports, RegisterGetInfoUnregisterThroughExports) {
    std::vector<u64> reg;
    push_guid(reg, kProbeA);
    push_guid(reg, MFT_CATEGORY_VIDEO_DECODER);
    reg.insert(reg.end(), {put_wstr(u"probe"), kMftEnumAsync, 1, h264, 1, nv12, 0});
    ASSERT_EQ(call_tx("MFTRegister", reg), S_OK_HR);
    std::vector<u64> info;
    push_guid(info, kProbeA);
    const GuestAddr name = out_ptr(), in = out_ptr(), cin = alloc(4), out = out_ptr(), cout = alloc(4), at = out_ptr();
    info.insert(info.end(), {name, in, cin, out, cout, at});
    ASSERT_EQ(call_tx("MFTGetInfo", info), S_OK_HR);
    EXPECT_EQ(rd32(cin), 1u);
    EXPECT_EQ(rd32(cout), 1u);
    EXPECT_NE(rd_ptr(at), 0u);
    (void)release(MfIface::Attributes, static_cast<GuestAddr>(rd_ptr(at)));
    std::vector<u64> un;
    push_guid(un, kProbeA);
    EXPECT_EQ(call_tx("MFTUnregister", un), S_OK_HR);
    // Recorded "MFTGetInfo(CLSID_MSH265DecoderMFT) -> 80070002" for an unregistered CLSID.
    EXPECT_EQ(call_tx("MFTGetInfo", info), 0x80070002u);
    // The remaining entries reach their components.
    const GuestAddr pc = out_ptr();
    EXPECT_EQ(call_tx("MFGetPluginControl", {pc}), S_OK_HR);
    EXPECT_EQ(call_tx("MFGetPluginControl", {0}), 0x80070057u);
    const GuestAddr ta = out_ptr();
    EXPECT_EQ(call_tx("MFCreateTransformActivate", {ta}), S_OK_HR);
    (void)release(MfIface::Activate, static_cast<GuestAddr>(rd_ptr(ta)));
    const GuestAddr merit = alloc(4);
    EXPECT_EQ(call_tx("MFGetMFTMerit", {make_fake({IID_IMFTransform}), 0, 0, merit}), 0x8000FFFFu);
    std::vector<u64> e2;
    push_guid(e2, MFT_CATEGORY_VIDEO_DECODER);
    const GuestAddr ppp = out_ptr(), pn = alloc(4);
    e2.insert(e2.end(), {kMftEnumSync, 0, 0, 0, ppp, pn});
    EXPECT_EQ(call_tx("MFTEnum2", e2), S_OK_HR);
    EXPECT_EQ(rd32(pn), 1u);  // the packaged HEVC decoder
}

INSTANTIATE_TEST_SUITE_P(Bits, MfTransformExports, ::testing::Bool(), bits_name);

} // namespace
