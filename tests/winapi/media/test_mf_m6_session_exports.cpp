// The staged mf.dll / mfplat.dll / evr.dll export tables. Every export
// kImplemented lists is in a table, with the import library's x86 stdcall bytes, and
// reaches its component (NULL out parameters give the recorded HRESULTs).
#include "mf_platform_fixture.hpp"
#include "mf_oracle_replay.hpp"

#include "winapi/media/mf/mf_session_exports.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"

#include <map>
#include <set>
#include <string>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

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

const std::map<std::string, std::set<std::string>> kImplemented = {
    {"mf.dll",
     {"MFCreateMediaSession", "MFCreatePMPMediaSession", "MFCreateTopology", "MFCreateTopologyNode", "MFCreateTopoLoader",
      "MFGetTopoNodeCurrentType", "MFCreatePresentationClock", "MFCreateAudioRenderer", "MFCreateAudioRendererActivate",
      "MFCreateVideoRenderer", "MFCreateVideoRendererActivate", "MFCreateSampleGrabberSinkActivate", "MFShutdownObject",
      "MFGetService", "MFCreateSimpleTypeHandler", "MFCreateStandardQualityManager", "MFCreateSampleCopierMFT",
      "MFCreateAggregateSource", "MFCreateSequencerSource", "MFCreateSequencerSegmentOffset", "CreateNamedPropertyStore",
      "MFRequireProtectedEnvironment"}},
    {"mfplat.dll", {"MFCreateSystemTimeSource"}},
    {"evr.dll",
     {"MFCreateVideoPresenter", "MFCreateVideoMixer", "MFCreateVideoMixerAndPresenter", "MFCreateVideoSampleAllocator",
      "MFCreateVideoSampleFromSurface", "MFGetPlaneSize", "MFIsFormatYUV"}},
    {"dxva2.dll", {"DXVA2CreateDirect3DDeviceManager9"}},
};

class MfM6Exports : public MfPlatformFixture {
protected:
    void SetUp() override {
        MfPlatformFixture::SetUp();
        rec = Recording::load("mf_m6_session_probe", is64 ? 64 : 32);
        tables["mf.dll"] = create_mf_session_exports(mgr);
        tables["mfplat.dll"] = create_mfplat_session_exports(mgr);
        tables["evr.dll"] = create_evr_exports(mgr);
        tables["dxva2.dll"] = create_dxva2_exports(mgr);
    }
    u32 call(const std::string& dll, const std::string& name, const std::vector<u64>& args) {
        for (auto& e : tables[dll].entries) {
            if (e.name != name) continue;
            place_args_on(cpu, args);
            e.handler(marshaler);
            return static_cast<u32>(cpu.gpr.rax);
        }
        ADD_FAILURE() << dll << "!" << name << " not in a staged table";
        return 0xDEADBEEF;
    }
    u32 recorded(const std::string& name, const std::string& sec) { return rec.row(name, sec).hr; }
    Recording rec;
    std::map<std::string, DllExports> tables;
};

TEST_P(MfM6Exports, EveryImplementedExportIsInATable) {
    std::map<std::string, std::map<std::string, u16>> lib;
    for (const auto& e : kTable) lib[e.dll][e.name] = e.bytes;
    for (const auto& [dll, names] : kImplemented) {
        std::set<std::string> staged;
        for (const auto& e : tables[dll].entries) {
            staged.insert(e.name);
            ASSERT_TRUE(lib[dll].count(e.name)) << dll << "!" << e.name << " is not in the import library";
            EXPECT_EQ(e.stdcall_bytes, lib[dll][e.name]) << dll << "!" << e.name;
        }
        for (const auto& n : names) {
            EXPECT_TRUE(lib[dll].count(n)) << dll << "!" << n << " is not in the import library";
            EXPECT_TRUE(staged.count(n)) << dll << "!" << n << " is implemented but in no staged table";
        }
        for (const auto& n : staged) EXPECT_TRUE(names.count(n)) << dll << "!" << n << " is staged but not marked implemented";
    }
}

TEST_P(MfM6Exports, NullOutParametersAsRecorded) {
    namespace ms = mfsession;
    // Recorded rows of the probe sections that call each export with a NULL out.
    EXPECT_EQ(call("mf.dll", "MFCreateVideoRendererActivate", {0x1234, 0}),
              recorded("MFCreateVideoRendererActivate(hwnd, NULL)", "EVR"));
    EXPECT_EQ(call("mf.dll", "MFCreateVideoRenderer", {put_guid(ms::IID_IMFMediaSink), 0}),
              recorded("MFCreateVideoRenderer(IMFMediaSink, NULL)", "EVR"));
    EXPECT_EQ(call("mf.dll", "MFCreateSimpleTypeHandler", {0}),
              recorded("sth MFCreateSimpleTypeHandler(NULL)", "Simple type handler"));
    EXPECT_EQ(call("mf.dll", "MFShutdownObject", {0}), recorded("MFShutdownObject(NULL)", "Small exports"));
    EXPECT_EQ(call("mf.dll", "CreateNamedPropertyStore", {0}), recorded("CreateNamedPropertyStore(NULL)", "Small exports"));
    // A created object through the table is a live component.
    const GuestAddr o = out_ptr();
    ASSERT_EQ(call("mf.dll", "MFCreateTopology", {o}), 0u);
    const GuestAddr topo = static_cast<GuestAddr>(rd_ptr(o));
    EXPECT_TRUE(mgr.table().find(topo).has_value());
    (void)mgr.table().release(marshaler, topo);
    const GuestAddr ts = out_ptr();
    ASSERT_EQ(call("mfplat.dll", "MFCreateSystemTimeSource", {ts}), 0u);
    (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(ts)));
    // MFSequencerSegmentOffset's MFTIME takes two x86 slots.
    const GuestAddr pv = alloc(24);
    std::vector<u64> args{7};
    if (is64) {
        args.push_back(5000000);
    } else {
        args.push_back(5000000);
        args.push_back(0);
    }
    args.push_back(pv);
    ASSERT_EQ(call("mf.dll", "MFCreateSequencerSegmentOffset", args), 0u);
    EXPECT_EQ(memory.read_u16(pv).value(), 13u);  // VT_UNKNOWN
    (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(pv + 8)));
    EXPECT_EQ(call("evr.dll", "MFIsFormatYUV", {0x3231564E /* NV12 */}), 1u);
}

INSTANTIATE_TEST_SUITE_P(Bits, MfM6Exports, ::testing::Bool(), bits_name);

}  // namespace
