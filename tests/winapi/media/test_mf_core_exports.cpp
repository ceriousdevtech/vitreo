// The staged platform-core export table (create_mfplat_core_exports). Each
// entry's x86 stdcall byte count must equal the SDK import library's
// (mf_export_table.inc), and calls through the table must read their arguments
// per ABI: 64-bit by-value arguments split over two x86 slots, a GUID by value
// over four (by reference on x64), and the recorded "(NULL out): exception
// c0000005" rows must raise the access violation in the guest. Expected values
// come from the oracle recordings.
#include "mf_platform_fixture.hpp"
#include "mf_oracle_replay.hpp"

#include "winapi/media/mfplat/mf_core_exports.hpp"
#include "winapi/media/media_iids.hpp"

#include <atomic>
#include <cstdlib>
#include <map>
#include <set>
#include <sstream>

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

constexpr MfGuid FORMAT_WaveFormatEx =
    mf_guid(0x05589f81, 0xc356, 0x11ce, 0xbf, 0x01, 0x00, 0xaa, 0x00, 0x55, 0x59, 0x5a);
constexpr MfGuid MFMediaType_Audio =
    mf_guid(0x73647561, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);

class MfCoreExportsTest : public MfPlatformFixture {
protected:
    void SetUp() override {
        MfPlatformFixture::SetUp();
        core = create_mfplat_core_exports(mgr);
        for (usize i = 0; i < core.entries.size(); ++i) core_index[core.entries[i].name] = i;
    }
    u64 call_core(const std::string& name, const std::vector<u64>& args) {
        auto it = core_index.find(name);
        EXPECT_NE(it, core_index.end()) << name;
        if (it == core_index.end()) return 0xDEADBEEF;
        cpu.pending_raise.active = false;
        place_args_on(cpu, args);
        core.entries[it->second].handler(marshaler);
        return is64 ? cpu.gpr.rax : (cpu.gpr.rax & 0xFFFFFFFFu);
    }
    /// True (and cleared) when the last call left a guest access violation.
    bool raised_av() {
        const bool av = cpu.pending_raise.active && cpu.pending_raise.code == 0xC0000005u;
        cpu.pending_raise.active = false;
        return av;
    }
    u32 rd32(GuestAddr at) { return memory.read_u32(at).value(); }
    /// A GUID argument: by value (four dwords) on x86, by reference on x64.
    void push_guid(std::vector<u64>& args, const MfGuid& g) {
        if (is64) { args.push_back(put_guid(g)); return; }
        u32 d[4];
        std::memcpy(d, &g, 16);
        for (u32 v : d) args.push_back(v);
    }
    GuestAddr make_pcm_type() {
        const GuestAddr t = out_ptr();
        EXPECT_EQ(call_export("MFCreateMediaType", {t}), S_OK_HR);
        const GuestAddr type = static_cast<GuestAddr>(rd_ptr(t));
        // WAVEFORMATEX: PCM, 2 ch, 48000 Hz, 192000 B/s, align 4, 16 bits.
        const std::vector<u8> wfx = {1, 0, 2, 0, 0x80, 0xBB, 0, 0, 0x00, 0xEE, 0x02, 0, 4, 0, 16, 0, 0, 0};
        EXPECT_EQ(call_core("MFInitMediaTypeFromWaveFormatEx", {type, put_bytes(wfx), 18}), S_OK_HR);
        return type;
    }
    DllExports core;
    std::map<std::string, usize> core_index;
};

INSTANTIATE_TEST_SUITE_P(Bitness, MfCoreExportsTest, ::testing::Values(true, false), bits_name);

TEST_P(MfCoreExportsTest, EveryEntryMatchesTheImportLibrary) {
    std::map<std::string, u16> table;
    for (const auto& e : kTable) {
        if (std::string(e.dll) == "mfplat.dll") table[e.name] = e.bytes;
    }
    std::set<std::string> seen;
    for (const auto& e : core.entries) {
        EXPECT_TRUE(seen.insert(e.name).second) << "duplicate " << e.name;
        auto it = table.find(e.name);
        ASSERT_NE(it, table.end()) << e.name << " is not an mfplat.dll export";
        EXPECT_EQ(e.stdcall_bytes, it->second) << e.name;
        EXPECT_FALSE(e.internal) << e.name;
        EXPECT_TRUE(static_cast<bool>(e.handler)) << e.name;
    }
}

TEST_P(MfCoreExportsTest, GuestTableStillRefusesTheStagedExports) {
    // While the gate is off the guest-visible table keeps its refusals; the staged handlers live only in this separate table.
    const GuestAddr out = out_ptr();
    EXPECT_EQ(call_export("MFCreateEventQueue", {out}), E_NOTIMPL_HR);
    EXPECT_EQ(rd_ptr(out), 0u);
    EXPECT_EQ(call_core("MFCreateEventQueue", {out}), S_OK_HR);
    EXPECT_NE(rd_ptr(out), 0u);
    (void)hr(MfIface::MediaEventQueue, static_cast<GuestAddr>(rd_ptr(out)), 9);  // Shutdown
    (void)mgr.table().release(marshaler, static_cast<GuestAddr>(rd_ptr(out)));
}

TEST_P(MfCoreExportsTest, EventQueueRoundTripThroughExports) {
    const GuestAddr qo = out_ptr();
    ASSERT_EQ(call_core("MFCreateEventQueue", {qo}), S_OK_HR);
    const GuestAddr q = static_cast<GuestAddr>(rd_ptr(qo));
    const GuestAddr eo = out_ptr();
    // MFCreateMediaEvent(MEError = 1, GUID_NULL, E_FAIL, NULL, &event).
    ASSERT_EQ(call_core("MFCreateMediaEvent", {1, put_guid(MfGuid{}), 0x80004005u, 0, eo}), S_OK_HR);
    const GuestAddr ev = static_cast<GuestAddr>(rd_ptr(eo));
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, 6, {ev}), S_OK_HR);  // QueueEvent
    const GuestAddr got = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaEventQueue, q, 3, {1, got}), S_OK_HR);  // GetEvent(MF_EVENT_FLAG_NO_WAIT)
    EXPECT_EQ(rd_ptr(got), ev);
    const GuestAddr met = out_ptr(), status = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaEvent, ev, 33, {met}), S_OK_HR);     // GetType
    EXPECT_EQ(rd32(met), 1u);
    EXPECT_EQ(hr(MfIface::MediaEvent, ev, 35, {status}), S_OK_HR);  // GetStatus
    EXPECT_EQ(rd32(status), 0x80004005u);
    (void)hr(MfIface::MediaEventQueue, q, 9);
    (void)mgr.table().release(marshaler, ev);
    (void)mgr.table().release(marshaler, ev);
    (void)mgr.table().release(marshaler, q);
}

TEST_P(MfCoreExportsTest, SixtyFourBitArgumentsSplitOnX86) {
    // MFAverageTimePerFrameToFrameRate(UINT64, UINT32*, UINT32*): every
    // recorded numeric row, through the table.
    const Recording r = Recording::load("mf_m1_types_probe", is64 ? 64 : 32);
    int replayed = 0;
    for (const Row& row : r.rows_with_prefix("MFAverageTimePerFrameToFrameRate(")) {
        const std::string arg = row.name.substr(std::string("MFAverageTimePerFrameToFrameRate(").size());
        if (arg.empty() || arg[0] < '0' || arg[0] > '9') continue;
        const u64 avg = std::strtoull(arg.c_str(), nullptr, 10);
        const GuestAddr num = out_ptr(), den = out_ptr();
        std::vector<u64> args;
        push64(args, avg);
        args.push_back(num);
        args.push_back(den);
        EXPECT_EQ(call_core("MFAverageTimePerFrameToFrameRate", args), row.hr) << row.line;
        if (row.hr == S_OK_HR) {
            EXPECT_EQ(std::to_string(rd32(num)) + "/" + std::to_string(rd32(den)), row.rest) << row.line;
        }
        ++replayed;
    }
    EXPECT_GT(replayed, 20);
}

TEST_P(MfCoreExportsTest, ScheduleAndCancelCarryTheKey) {
    const GuestAddr cb = make_fake({kIID_IMFAsyncCallback});
    auto invoked = std::make_shared<std::atomic<int>>(0);
    fake(cb).slots[3] = [](Marshaler&, const u64*, usize) { return E_NOTIMPL_HR; };  // GetParameters
    fake(cb).slots[4] = [invoked](Marshaler&, const u64*, usize) { ++*invoked; return S_OK_HR; };
    const GuestAddr key = out_ptr();
    std::vector<u64> args{cb, 0};
    push64(args, static_cast<u64>(-5000));  // 5 s from now
    args.push_back(key);
    ASSERT_EQ(call_core("MFScheduleWorkItem", args), S_OK_HR);
    const u64 k = memory.read_u64(key).value();
    ASSERT_NE(k, 0u);
    std::vector<u64> cancel;
    push64(cancel, k);
    EXPECT_EQ(call_core("MFCancelWorkItem", cancel), S_OK_HR);
    // A second cancel of the same key: the component's recorded refusal.
    EXPECT_EQ(call_core("MFCancelWorkItem", cancel), mgr.queues().cancel(marshaler, k));
    EXPECT_EQ(invoked->load(), 0);
}

TEST_P(MfCoreExportsTest, PutWorkItemInvokesOnAWorker) {
    const GuestAddr cb = make_fake({kIID_IMFAsyncCallback});
    auto invoked = std::make_shared<std::atomic<int>>(0);
    fake(cb).slots[3] = [](Marshaler&, const u64*, usize) { return E_NOTIMPL_HR; };
    fake(cb).slots[4] = [invoked](Marshaler&, const u64*, usize) { ++*invoked; return S_OK_HR; };
    EXPECT_EQ(call_core("MFPutWorkItem", {MfWorkQueues::kStandard, cb, 0}), S_OK_HR);
    EXPECT_TRUE(eventually([&] { return invoked->load() == 1; }));
}

TEST_P(MfCoreExportsTest, GuidByValueOnX86ByReferenceOnX64) {
    const GuestAddr type = make_pcm_type();
    const GuestAddr am = out_ptr();
    std::vector<u64> args{type};
    push_guid(args, FORMAT_WaveFormatEx);
    args.push_back(am);
    ASSERT_EQ(call_core("MFCreateAMMediaTypeFromMFMediaType", args), S_OK_HR);
    const GuestAddr p = static_cast<GuestAddr>(rd_ptr(am));
    ASSERT_NE(p, 0u);
    // AM_MEDIA_TYPE: majortype at 0, formattype at 44 (both bitnesses).
    EXPECT_EQ(marshaler.read_struct<MfGuid>(p).value(), MFMediaType_Audio);
    EXPECT_EQ(marshaler.read_struct<MfGuid>(p + 44).value(), FORMAT_WaveFormatEx);
    (void)mgr.table().release(marshaler, type);
}

TEST_P(MfCoreExportsTest, BufferFromMediaTypeReadsTheDuration) {
    // The audio rule (mf_m1_addenda_probe "Buffer from type audio grid"):
    // 192000 B/s for 1 s, block 4: ((192000/16)+1)*16+1 rounded up to 4.
    const GuestAddr type = make_pcm_type();
    const GuestAddr out = out_ptr();
    std::vector<u64> args{type};
    push64(args, 10000000);
    args.push_back(0);
    args.push_back(0);
    args.push_back(out);
    ASSERT_EQ(call_core("MFCreateMediaBufferFromMediaType", args), S_OK_HR);
    const GuestAddr buf = static_cast<GuestAddr>(rd_ptr(out));
    const GuestAddr max = out_ptr();
    EXPECT_EQ(hr(MfIface::MediaBuffer, buf, 7, {max}), S_OK_HR);  // GetMaxLength
    EXPECT_EQ(rd32(max), 192020u);
    (void)mgr.table().release(marshaler, buf);
    (void)mgr.table().release(marshaler, type);
}

TEST_P(MfCoreExportsTest, RecordedNullOutputsFaultInTheGuest) {
    const Recording plat = Recording::load("mf_platform_probe", is64 ? 64 : 32);
    const Recording types = Recording::load("mf_m1_types_probe", is64 ? 64 : 32);
    const std::string av = "exception c0000005";
    const GuestAddr ao = out_ptr();
    ASSERT_EQ(call_export("MFCreateAttributes", {ao, 1}), S_OK_HR);
    const GuestAddr attrs = static_cast<GuestAddr>(rd_ptr(ao));

    ASSERT_EQ(plat.fact("MFGetAttributesAsBlobSize(NULL out): "), av);
    (void)call_core("MFGetAttributesAsBlobSize", {attrs, 0});
    EXPECT_TRUE(raised_av());
    ASSERT_EQ(plat.fact("MFGetAttributesAsBlob(NULL buf): "), av);
    (void)call_core("MFGetAttributesAsBlob", {attrs, 0, 64});
    EXPECT_TRUE(raised_av());
    ASSERT_EQ(plat.fact("MFCreateStreamDescriptor(NULL out): "), av);
    const GuestAddr type = make_pcm_type();
    const GuestAddr arr = alloc(8);
    ASSERT_TRUE(marshaler.write_ptr(arr, type).is_ok());
    (void)call_core("MFCreateStreamDescriptor", {0, 1, arr, 0});
    EXPECT_TRUE(raised_av());
    ASSERT_EQ(types.fact("MFAverageTimePerFrameToFrameRate(NULL num): "), av);
    std::vector<u64> args;
    push64(args, 333667);
    args.push_back(0);
    args.push_back(out_ptr());
    (void)call_core("MFAverageTimePerFrameToFrameRate", args);
    EXPECT_TRUE(raised_av());
    ASSERT_EQ(types.fact("MFCreateAudioMediaType(NULL out): "), av);
    const std::vector<u8> wfx = {1, 0, 2, 0, 0x80, 0xBB, 0, 0, 0x00, 0xEE, 0x02, 0, 4, 0, 16, 0, 0, 0};
    (void)call_core("MFCreateAudioMediaType", {put_bytes(wfx), 0});
    EXPECT_TRUE(raised_av());
    (void)mgr.table().release(marshaler, type);
    (void)mgr.table().release(marshaler, attrs);
}

TEST_P(MfCoreExportsTest, CalculateBitmapImageSizeMatchesRecording) {
    const Recording r = Recording::load("mf_m1_addenda_probe", is64 ? 64 : 32);
    const auto lines = r.section("MFCalculateBitmapImageSize");
    ASSERT_GT(lines.size(), 20u);
    for (const std::string& line : lines) {
        const usize arrow = line.find(" -> ");
        if (line.rfind("NULL pbKnown", 0) == 0) continue;  // replayed below
        ASSERT_NE(arrow, std::string::npos) << line;
        std::istringstream in(line.substr(0, arrow));
        std::string comp_name, size_tok;
        u32 bits = 0;
        in >> comp_name >> bits;
        i32 w = 64, h = 48;
        u32 size_image = 0, cb = 40, bi_size = 40;
        std::string tok;
        while (in >> tok) {
            if (tok == "bits") continue;
            if (tok == "biSizeImage") { in >> size_image; continue; }
            if (tok == "cb") { in >> cb; continue; }
            if (tok == "biSize") { in >> bi_size; continue; }
            const usize x = tok.find('x');
            ASSERT_NE(x, std::string::npos) << line;
            w = std::atoi(tok.substr(0, x).c_str());
            h = std::atoi(tok.substr(x + 1).c_str());
        }
        u32 comp = 0;
        if (comp_name == "BI_RGB") comp = 0;
        else if (comp_name == "BI_BITFIELDS") comp = 3;
        else {
            ASSERT_EQ(comp_name.size(), 4u) << line;
            std::memcpy(&comp, comp_name.data(), 4);
        }
        // BITMAPINFOHEADER (40 bytes, same layout on both bitnesses).
        std::vector<u8> bmi(40, 0);
        auto put = [&](usize at, u32 v, usize n) { std::memcpy(bmi.data() + at, &v, n); };
        put(0, bi_size, 4);
        put(4, static_cast<u32>(w), 4);
        put(8, static_cast<u32>(h), 4);
        put(12, 1, 2);
        put(14, bits, 2);
        put(16, comp, 4);
        put(20, size_image, 4);
        const GuestAddr size = out_ptr(), known = out_ptr();
        ASSERT_TRUE(memory.write_u32(size, 0).is_ok());
        ASSERT_TRUE(memory.write_u32(known, 7).is_ok());
        const u32 got = static_cast<u32>(call_core("MFCalculateBitmapImageSize", {put_bytes(bmi), cb, size, known}));
        const std::string tail = line.substr(arrow + 4);
        EXPECT_EQ(got, static_cast<u32>(std::strtoul(tail.substr(0, 8).c_str(), nullptr, 16))) << line;
        const std::string want_size = word(tail, "size");
        if (want_size.rfind("untouched", 0) == 0) EXPECT_EQ(rd32(size), 0u) << line;
        else EXPECT_EQ(std::to_string(rd32(size)), want_size) << line;
        EXPECT_EQ(std::to_string(rd32(known)), word(tail, "known")) << line;
        EXPECT_FALSE(raised_av()) << line;
    }
    // pbKnown is _Out_opt_ (mfapi.h); recorded "NULL pbKnown" rows (BI_RGB
    // 32 64x48).
    std::vector<u8> bmi(40, 0);
    bmi[0] = 40; bmi[4] = 64; bmi[8] = 48; bmi[12] = 1; bmi[14] = 32;
    const GuestAddr size = out_ptr();
    EXPECT_EQ(call_core("MFCalculateBitmapImageSize", {put_bytes(bmi), 40, size, 0}),
              r.row("NULL pbKnown", "MFCalculateBitmapImageSize").hr);
    EXPECT_EQ(r.fact("NULL pbKnown size="), std::to_string(rd32(size)));
}

} // namespace
