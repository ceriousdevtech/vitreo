// SPDX-License-Identifier: LGPL-2.1-only
//
// Every row of the M4 recordings -- mf_dxgi_probe{64,32} (M0's DXGI manager,
// DXGI buffer and allocator sections) and mf_m4_dxgi_probe{64,32} -- has an
// owner: a named test that replays it, or an entry of the not-reproduced
// table with its reason. The replay tests compare whole sections line by line
// (Recording::section), so a section's owner owns each of its rows; the rows
// a replay rewrites or tolerates are listed in kRowOwners with the deviation
// that explains them. A row in a section nobody owns fails, so a re-recording
// that adds a section has to add its replay. M7: mf_m4_d3d_video_probe
// (winoracle-gpu; its M4 sections are the WARP rows again, byte for byte) and
// mf_m7_gpu_probe "== M7 D3D video more" join; their decoder rows are owned
// by keyword (kD3DVideoOwners) because each case repeats the same row kinds.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <string>
#include <vector>

namespace {

struct SectionOwner {
    const char* file;     // recording base name (both bitnesses)
    const char* section;  // "== <section>"
    const char* test;     // "Suite.Test" (parameterized instances match); null = not reproduced
    const char* reason;   // why, when test is null
};

const SectionOwner kSections[] = {
    // ---- mf_dxgi_probe (M0)
    {"mf_dxgi_probe", "Environment", nullptr, "probe bookkeeping"},
    {"mf_dxgi_probe", "IMFDXGIDeviceManager", "MfDxgiManagerTest.ReplaysTheM0ManagerSection", ""},
    {"mf_dxgi_probe", "IMFDXGIBuffer", "MfDxgiBufferTest.ReplaysTheM0BufferSection", ""},
    {"mf_dxgi_probe", "IMFVideoSampleAllocatorEx system", "MfSampleAllocatorTest.ReplaysTheM0SystemSection", ""},
    {"mf_dxgi_probe", "IMFVideoSampleAllocatorEx d3d11", "MfSampleAllocatorTest.ReplaysTheM0D3D11Section", ""},
    {"mf_dxgi_probe", "IMFVideoSampleAllocatorCallback", "MfSampleAllocatorTest.ReplaysTheM0CallbackSection", ""},
    // ---- mf_m4_dxgi_probe
    {"mf_m4_dxgi_probe", "Environment", nullptr, "probe bookkeeping"},
    {"mf_m4_dxgi_probe", "Manager refs", "MfDxgiManagerTest.ReplaysTheM4ManagerSections", ""},
    {"mf_m4_dxgi_probe", "Manager lock and device lock", "MfDxgiManagerTest.ReplaysTheM4ManagerSections", ""},
    {"mf_m4_dxgi_probe", "Manager mode", "MfDxgiManagerTest.ReplaysTheM4ManagerSections", ""},
    {"mf_m4_dxgi_probe", "DXGI buffer more", "MfDxgiBufferTest.ReplaysTheM4BufferSections", ""},
    {"mf_m4_dxgi_probe", "DXGI buffer P010", "MfDxgiBufferTest.ReplaysTheM4BufferSections", ""},
    {"mf_m4_dxgi_probe", "DXGI buffer storage", "MfDxgiBufferTest.ReplaysTheM4BufferSections", ""},
    {"mf_m4_dxgi_probe", "Allocator more", "MfSampleAllocatorTest.ReplaysTheM4AllocatorSections", ""},
    {"mf_m4_dxgi_probe", "Allocator notify ex", "MfSampleAllocatorTest.ReplaysTheM4AllocatorSections", ""},
    {"mf_m4_dxgi_probe", "Format maps", "MfDxgiBufferTest.FormatMapsReplay", ""},
};

struct RowOwner {
    const char* section;  // "" = any section of either file
    const char* prefix;   // the row starts with this
    const char* test;     // null = not reproduced
    const char* reason;
};

// Rows owned other than by their section's replay: the "== D3D11 device"
// rows (the D3D11 front-end's own tests own Vitreo's answers), the adapter
// identity, the D3D-video placeholder, and the rows a replay rewrites or
// tolerates (each a known deviation).
const RowOwner kRowOwners[] = {
    {"D3D11 device", "D3D11CreateDevice(HARDWARE, VIDEO_SUPPORT|BGRA_SUPPORT) -> ",
     "MfKillSwitchM4D3D11.GuestVisibleD3D11Unchanged", "Vitreo's device created with the probe's flags"},
    {"D3D11 device", "driver: ", nullptr, "the oracle adapter's identity (Vitreo's device is Metal's)"},
    {"D3D11 device", "feature level: ", nullptr,
     "the oracle adapter's identity (Vitreo's feature level is its own, owned by the D3D11 device tests)"},
    {"D3D11 device", "QI ID3D11VideoDevice -> ", "MfKillSwitchM4D3D11.GuestVisibleD3D11Unchanged",
     "Vitreo's device answers no ID3D11VideoDevice either (decision 4; M4 decodes on VideoToolbox)"},
    {"D3D11 device", "CheckFormatSupport(", "MfKillSwitchM4D3D11.GuestVisibleD3D11Unchanged",
     "the Windows row less the video-engine bits"},
    {"D3D video", "video device: absent", "D3D11ManagerTest.VideoInterfacesMatchWindowsNoVideoDeviceButAContext",
     "the oracle adapter has no ID3D11VideoDevice, so no D3D-video rows exist yet; D3D mode is "
     "Learn-provisional (MfVideoDecoderD3D.*)"},
    {"IMFDXGIDeviceManager", "OpenDeviceHandle(NULL): exception c0000005",
     "MfDxgiManagerTest.ReplaysTheM0ManagerSection", "deviation: Windows faults, Vitreo returns E_POINTER"},
    {"IMFVideoSampleAllocatorEx system", "allocator final Release -> ",
     "MfSampleAllocatorTest.ReplaysTheM0SystemSection",
     "the count races the work-queue return of the last sample on Windows too; 0 or 1 accepted"},
};

// The D3D11-mode decoder rows of "== D3D video" (mf_m4_d3d_video_probe) and
// "== M7 D3D video more" (mf_m7_gpu_probe): the first entry whose keyword
// the row contains owns it. Rows of a rule Vitreo does not follow yet name
// the test that pins today's behaviour.
struct KeywordOwner {
    const char* keyword;
    const char* test;  // null = not reproduced
    const char* reason;
};
const KeywordOwner kD3DVideoOwners[] = {
    {"child process exit", nullptr, "probe bookkeeping (each codec case runs in a child process)"},
    {"video device: ", "MfKillSwitchM4D3D11.GuestVisibleD3D11Unchanged",
     "deviation (decision 4): Vitreo's device has no ID3D11VideoDevice; decoding is VideoToolbox"},
    {"decoder profile count", "MfKillSwitchM4D3D11.GuestVisibleD3D11Unchanged", "decision 4, as above"},
    {"GetVideoService(", "MfKillSwitchM4D3D11.GuestVisibleD3D11Unchanged", "decision 4, as above"},
    {"ResetDevice", "MfVideoDecoderD3D.ResetDeviceRowsReplay",
     "D7: no output after ResetDevice(dev2), as Windows; its blocks return NEED_MORE_INPUT (decision 2); the "
     "M4 'ProcessOutput after ResetDevice -> 00000000' rows are a picture the GPU had already decoded (timing)"},
    {"before reset", "MfVideoDecoderD3D.ResetDeviceRowsReplay", "D7, as above"},
    {"reset: ", "MfVideoDecoderD3D.ResetDeviceRowsReplay", "D7, as above"},
    {"SET_D3D_MANAGER(0)", "MfVideoDecoderD3D.ClearingTheManagerReturns",
     "D8 deviation: Windows blocks after clearing the manager; Vitreo returns (decision 2)"},
    {"after clear", "MfVideoDecoderD3D.ClearingTheManagerReturns", "D8, as above"},
    {"before clear", "MfVideoDecoderD3D.ClearingTheManagerReturns", "D8, as above"},
    {"client sample", "MfVideoDecoderD3D.ClientSampleRows", "D4; the 'nothing due' state is timing (no input fed)"},
    {"after client rows", "MfVideoDecoderD3D.ClientSampleRows", "D4, as above"},
    {"COMMAND_DRAIN after", "MfVideoDecoderD3D.ClientSampleRows", "the drain that precedes the D4 rows"},
    {"SetOutputType(P010", "MfVideoDecoderD3D.D3DOutputTypeLists", "D3: P010 (and TEST_ONLY) before the stream"},
    {"SetInputType ->", "MfVideoDecoderD3D.Main10OutputsP010Textures", "the Main10 case's setup"},
    {"[stream ", "MfVideoDecoderD3D.AllocatorAttributesAsRecorded", "D5 allocator attribute rules"},
    {"[mft ", "MfVideoDecoderD3D.AllocatorAttributesAsRecorded", "D5 allocator attribute rules"},
    {"distinct_textures=1 ", "MfVideoDecoderD3D.H264OutputsAreSlicesOfOneArray",
     "D1: one array; subs= (which slice) is decoder timing, never pinned"},
    {"distinct_textures", nullptr, "HEVC texture reuse (distinct texture objects) is owed"},
    {" texture: ", "MfVideoDecoderD3D.H264OutputsAreSlicesOfOneArray",
     "D1: H.264 MaxDpbFrames + 7 slices of one BIND_DECODER array (binds / misc / usage: "
     "AllocatorAttributesAsRecorded; HEVC array=1)"},
    {"blocks", "MfVideoDecoderD3D.HoldTraceReplaysWinoracleGpu",
     "D6: H.264 blocks from the decode model (input lag 10, slices busy in the DPB / queue / app: "
     "MediaH264DecodeModel.HoldRunsReplayWinoracleGpu replays every row); HEVC's cap 11: "
     "BackPressureIsPerCodecNotMinimumCount"},
    {"blocked ProcessOutput", "MfVideoDecoderD3D.BackPressureIsPerCodecNotMinimumCount", "D6, as above"},
    {"stays blocked", "MfVideoDecoderD3D.HoldTraceReplaysWinoracleGpu", "D6: a drain release that frees no slice"},
    {"output types ->", "MfVideoDecoderD3D.D3DOutputTypeLists", "D3 output type lists"},
    {"not offered before the stream", "MfVideoDecoderD3D.D3DOutputTypeLists", "D3 HEVC P010 only after the stream"},
    {"D3D mode MFVideoFormat_", "MfVideoDecoderD3D.D3DOutputTypeLists", "D3 non-texture subtypes in D3D mode"},
    {"StreamInfo", "MfVideoDecoderD3D.StreamInfoProvidesSamplesForEverySubtype", "D2 stream info rows"},
    {"stream change after", "MfVideoDecoderD3D.StreamChangeKeepsD3DMode", "stream change in D3D mode"},
    {"manager refcount", "MfVideoDecoderD3D.ReleaseWithOutstandingSamplesLeavesNoObjects", "manager references"},
    {"manager final Release", "MfVideoDecoderD3D.ReleaseWithOutstandingSamplesLeavesNoObjects", "manager references"},
    {"SET_D3D_MANAGER(dxgi manager)", "MfVideoDecoderD3D.SetD3DManagerWithAVitreoDeviceSucceeds", ""},
    {"configure ->", "MfVideoDecoderD3D.SetD3DManagerWithAVitreoDeviceSucceeds", "the case's type setup"},
    {"NOTIFY_START_OF_STREAM", "MfVideoDecoderD3D.SetD3DManagerWithAVitreoDeviceSucceeds", "the case's setup"},
    {" output ", "MfVideoDecoderD3D.H264OutputsAreSlicesOfOneArray",
     "buffers / dxgi / barcode replayed; sub= (the array slice) is decoder timing, never pinned"},
};

bool starts_with(const std::string& s, const std::string& p) { return s.rfind(p, 0) == 0; }

bool test_exists(const std::string& owner) {
    const std::size_t dot = owner.find('.');
    const std::string suite = owner.substr(0, dot), test = owner.substr(dot + 1);
    const auto* u = ::testing::UnitTest::GetInstance();
    for (int i = 0; i < u->total_test_suite_count(); ++i) {
        const auto* s = u->GetTestSuite(i);
        const std::string sn = s->name();
        if (sn != suite && !(sn.size() > suite.size() &&
                             sn.compare(sn.size() - suite.size() - 1, std::string::npos, "/" + suite) == 0))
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

TEST(MfM4Replay, EveryRecordedRowHasAnOwner) {
    for (const auto& s : kSections)
        if (s.test) EXPECT_TRUE(test_exists(s.test)) << s.test << " (owner of '" << s.section << "')";
    for (const auto& r : kRowOwners)
        if (r.test) EXPECT_TRUE(test_exists(r.test)) << r.test << " (owner of '" << r.prefix << "')";
    std::size_t rows = 0, owned = 0, excused = 0;
    for (const char* base : {"mf_dxgi_probe", "mf_m4_dxgi_probe"}) {
        for (const char* bits : {"64", "32"}) {
            const std::string file = std::string(base) + bits + ".expected";
            for (const auto& [section, line] : rows_of(file)) {
                ++rows;
                const RowOwner* ro = nullptr;
                for (const auto& r : kRowOwners)
                    if ((r.section[0] == 0 || section == r.section) && starts_with(line, r.prefix)) ro = &r;
                if (ro) {
                    ++(ro->test ? owned : excused);
                    continue;
                }
                const SectionOwner* so = nullptr;
                for (const auto& s : kSections)
                    if (base == std::string(s.file) && section == s.section) so = &s;
                EXPECT_NE(so, nullptr) << file << " [" << section << "]: no owner for '" << line << "'";
                if (so) ++(so->test ? owned : excused);
            }
        }
    }
    EXPECT_GT(rows, 1200u);
    EXPECT_GT(owned, 20 * excused);

    // M7: the winoracle-gpu recordings.
    for (const auto& k : kD3DVideoOwners)
        if (k.test) EXPECT_TRUE(test_exists(k.test)) << k.test << " (owner of '" << k.keyword << "')";
    std::size_t d3d_rows = 0, d3d_owned = 0, d3d_excused = 0;
    struct GpuFile {
        const char* base;
        const char* only_section;  // "" = every section
    };
    for (const GpuFile& f : {GpuFile{"mf_m4_d3d_video_probe", ""}, GpuFile{"mf_m7_gpu_probe", "M7 D3D video more"}}) {
        for (const char* bits : {"64", "32"}) {
            const std::string file = std::string(f.base) + bits + ".expected";
            for (const auto& [section, line] : rows_of(file)) {
                if (f.only_section[0] != 0 && section != f.only_section) continue;
                if (section == "D3D video" || section == "M7 D3D video more") {
                    ++d3d_rows;
                    const KeywordOwner* ko = nullptr;
                    for (const auto& k : kD3DVideoOwners)
                        if (line.find(k.keyword) != std::string::npos) {
                            ko = &k;
                            break;
                        }
                    EXPECT_NE(ko, nullptr) << file << " [" << section << "]: no owner for '" << line << "'";
                    if (ko) ++(ko->test ? d3d_owned : d3d_excused);
                    continue;
                }
                // The M4 sections again: owned as the mf_m4_dxgi_probe rows
                // (recorded identical on winoracle-gpu).
                const RowOwner* ro = nullptr;
                for (const auto& r : kRowOwners)
                    if ((r.section[0] == 0 || section == r.section) && starts_with(line, r.prefix)) ro = &r;
                if (ro) continue;
                const SectionOwner* so = nullptr;
                for (const auto& s : kSections)
                    if (std::string(s.file) == "mf_m4_dxgi_probe" && section == s.section) so = &s;
                EXPECT_NE(so, nullptr) << file << " [" << section << "]: no owner for '" << line << "'";
            }
        }
    }
    EXPECT_GT(d3d_rows, 2500u);
    // Most rows replay; the excused ones are HEVC reuse (owed) and bookkeeping.
    EXPECT_GT(d3d_owned, 4 * d3d_excused);
}

}  // namespace
