// SPDX-License-Identifier: LGPL-2.1-only
//
// Every row of the M5 recordings -- mf_reader_probe{64,32} (M0's reader
// sections, owned by M5), mf_m5_source_probe{64,32} and
// mf_m5_converter_probe{64,32} -- has an owner: a named test that replays it,
// an entry of the not-reproduced table with its reason, or an OWED entry (a
// DISABLED_ replay whose differences are listed in the test and in the plan's
// resume notes). The replay tests compare whole sections line by line, so a
// section's owner owns each of its rows; "== Reader more" is owned per "--
// <title>" block, as MfReaderMore compares it. A row nobody owns fails, so a
// re-recording that adds a section has to add its replay.
//
// MfM5Replay.CataloguePromisesKept: every subtype the transform catalogue
// lists for the three converters (mf_transform_catalogue.cpp, copied from
// mf_m2_registry_probe "Catalogue types") is accepted by the converter's
// SetInputType / SetOutputType with a partner type the rows accept, or is
// one Windows' own converter refuses (cited row).
#include "mft_video_conv_driver.hpp"

#include "media/mf_test_containers.hpp"
#include "winapi/media/mfplat/mf_transform_catalogue.hpp"
#include "winapi/media/mft/mft_color_converter.hpp"
#include "winapi/media/mft/mft_resampler.hpp"
#include "winapi/media/mft/mft_video_processor.hpp"

#include <algorithm>
#include <fstream>
#include <map>
#include <set>

namespace vitreo::winapi::mftest {
namespace {

struct SectionOwner {
    const char* file;     // recording base name (both bitnesses)
    const char* section;  // "== <section>"; a trailing '*' matches a prefix
    const char* test;     // "Suite.Test"; null = not reproduced
    const char* reason;   // why, when test is null
};

const SectionOwner kSections[] = {
    // ---- mf_reader_probe (M0's reader rows)
    {"mf_reader_probe", "Environment", nullptr, "probe bookkeeping"},
    {"mf_reader_probe", "Reader creation", "MfReadWriteExports.CreationRowsReplay", ""},
    {"mf_reader_probe", "Reader streams", "MfReaderSync.StreamRowsReplay", ""},
    {"mf_reader_probe", "Reader types", "MfReaderSync.TypeRowsReplay", ""},
    {"mf_reader_probe", "Reader sync read", "MfReaderSync.SyncReadRowsReplay", ""},
    {"mf_reader_probe", "Reader seek flush", "MfReaderSync.SeekRowsReplay", ""},
    {"mf_reader_probe", "Reader async", "MfReaderAsync.AsyncRowsReplay", ""},
    {"mf_reader_probe", "Reader converters", "MfReaderSync.ConverterRowsReplay", ""},
    {"mf_reader_probe", "Reader custom source", "MfReaderGuestSource.EveryCustomSourceRowReplays", ""},
    // ---- mf_m5_source_probe
    {"mf_m5_source_probe", "Environment", nullptr, "probe bookkeeping"},
    {"mf_m5_source_probe", "End", nullptr, "probe bookkeeping"},
    {"mf_m5_source_probe", "Resolver sync", "MfResolverTest.SyncRowsReplay", ""},
    {"mf_m5_source_probe", "Resolver async", "MfResolverAsync.AsyncAndCancelRowsReplay", ""},
    {"mf_m5_source_probe", "Resolver URLs", "MfResolverTest.UrlFormsReplay", ""},
    {"mf_m5_source_probe", "Resolver byte streams", "MfResolverTest.ByteStreamHandlerRowsReplay", ""},
    {"mf_m5_source_probe", "Handler registry", "MfHandlersTest.RegistryHandlerIsCoCreated", ""},
    {"mf_m5_source_probe", "Supported lists", "MfHandlersTest.SupportedListsReplay", ""},
    {"mf_m5_source_probe", "Class factories", "MfReadWriteExports.ClassFactoryRowsReplay", ""},
    {"mf_m5_source_probe", "Source gap.mp4", "MfSourceRequests.GapSendsStreamTick", ""},
    // Every other "== Source <file>" section: the per-file replay (each file
    // must be one the test media generates, checked below).
    {"mf_m5_source_probe", "Source *", "MfMediaSourceTest.SamplesAndTypesReplayPerFile", ""},
    {"mf_m5_source_probe", "Source state machine", "MfMediaSourceStates.EventOrderOnStartSeekPauseStop", ""},
    {"mf_m5_source_probe", "Source requests", "MfSourceRequests.RequestRowsReplay", ""},
    {"mf_m5_source_probe", "Source services", "MfSourceServices.RateAndSeekInfoReplay", ""},
    {"mf_m5_source_probe", "Source buffers", "MfSourceBuffers.BufferRowsReplay", ""},
    {"mf_m5_source_probe", "Reader async more", "MfReaderAsync.MoreRowsReplay", ""},
    {"mf_m5_source_probe", "Reader D3D", "MfReaderD3D.RowsReplay", ""},
    {"mf_m5_source_probe", "Local handlers", "MfResolverAsync.AsyncAndCancelRowsReplay", ""},
    // ---- mf_m5_converter_probe
    {"mf_m5_converter_probe", "Environment", nullptr, "probe bookkeeping"},
    {"mf_m5_converter_probe", "End", nullptr, "probe bookkeeping"},
    {"mf_m5_converter_probe", "VP identity", "MfVideoProcessor.IdentityRowsReplay", ""},
    {"mf_m5_converter_probe", "VP types", "MfVideoProcessor.TypeRowsReplay", ""},
    {"mf_m5_converter_probe", "VP conversions", "MfVideoProcessor.ConversionRowsReplay", ""},
    {"mf_m5_converter_probe", "VP controls", "MfVideoProcessor.ControlRowsReplay", ""},
    {"mf_m5_converter_probe", "VP streaming", "MfVideoProcessor.StreamingRowsReplay", ""},
    {"mf_m5_converter_probe", "VP frame rate", "MfVideoProcessor.FrameRateRowsReplay", ""},
    {"mf_m5_converter_probe", "VP D3D", "MfVideoProcessorD3D.SetD3DManagerAndStreamFlags", ""},
    {"mf_m5_converter_probe", "CC identity", "MfColorConverter.IdentityRowsReplay", ""},
    {"mf_m5_converter_probe", "CC types", "MfColorConverter.TypeRowsReplay", ""},
    {"mf_m5_converter_probe", "CC conversions", "MfColorConverter.ConversionRowsReplay", ""},
    {"mf_m5_converter_probe", "CC streaming", "MfColorConverter.StreamingRowsReplay", ""},
    {"mf_m5_converter_probe", "CC props", "MfColorConverter.PropsRowsReplay", ""},
    {"mf_m5_converter_probe", "CC DMO", "MfColorConverter.DmoRowsReplay", ""},
    {"mf_m5_converter_probe", "Resampler identity", "MfResampler.IdentityRowsReplay", ""},
    {"mf_m5_converter_probe", "Resampler types", "MfResampler.TypeRowsReplay", ""},
    {"mf_m5_converter_probe", "Resampler conversions", "MfResampler.ConversionRowsReplay", ""},
    {"mf_m5_converter_probe", "Resampler streaming", "MfResampler.SameRateStreamingRowsReplay", ""},
    {"mf_m5_converter_probe", "Resampler DMO", "MfResampler.DmoRowsReplay", ""},
    {"mf_m5_converter_probe", "Resampler props", "MfResampler.PropsRowsReplay", ""},
    // ---- mf_m5_fix_probe
    {"mf_m5_fix_probe", "Environment", nullptr, "probe bookkeeping"},
    {"mf_m5_fix_probe", "End", nullptr, "probe bookkeeping"},
    {"mf_m5_fix_probe", "Fix byte stream refs", nullptr,
     "reference counts on a guest stream (a deviation, MfReaderMore.ByteStreamReferenceRowsReplay) and a "
     "url=NULL resolution of an unnamed guest stream, whose counts race the handler's teardown (64 vs 32 differ)"},
    {"mf_m5_fix_probe", "Fix AAC multi-frame", "MfReaderMore.AacMultiFrameRowsReplay", ""},
    {"mf_m5_fix_probe", "Fix type keys", "MfReaderMore.TypeKeyRowsReplay", ""},
    {"mf_m5_fix_probe", "Fix reader buffers", "MfReaderMore.ResamplerBufferRowsReplay", ""},
    {"mf_m5_fix_probe", "Fix decoder keys", "MfReaderDecoderStreaming.H264RowsReplay", "(and HevcRowsReplay)"},
    // ---- mf_m5_fix2_probe
    {"mf_m5_fix2_probe", "Environment", nullptr, "probe bookkeeping"},
    {"mf_m5_fix2_probe", "End", nullptr, "probe bookkeeping"},
    {"mf_m5_fix2_probe", "Fix2 resolver hints", "MfResolverTest.ByteStreamHintRowsReplay", ""},
    {"mf_m5_fix2_probe", "Fix2 intermediate", "MfReaderIntermediate.Mp3RowsReplay", "(one test per file)"},
    {"mf_m5_fix2_probe", "Fix2 decoder streaming", "MfReaderDecoderStreaming.HevcRowsReplay",
     "(and H264RowsReplay); the input counts before the first output are the in-box decoders' thread timing"},
    // ---- mf_m5_fix3_probe
    {"mf_m5_fix3_probe", "Environment", nullptr, "probe bookkeeping"},
    {"mf_m5_fix3_probe", "End", nullptr, "probe bookkeeping"},
    {"mf_m5_fix3_probe", "Fix3 resampler buffers", "MfReaderMore.ResamplerBufferRowsReplay",
     "(the buffer letters are the pool's and the heap's; the aac read 2 and mp3 tail max rows are a deviation)"},
};

// "== Reader more" blocks ("-- <title>") and their owners; owed = a block
// with rows the replay leaves out (listed in test_mf_reader_more.cpp).
struct ChunkOwner {
    const char* chunk;
    const char* test;
    bool owed;
};
const ChunkOwner kReaderMore[] = {
    // The reads through a rate-changing resampler replay by decision 9 (leading frames).
    {"-- aac_lc48.aac", "MfReaderMore.AudioFileRowsReplay", false},
    {"-- mp3_44s.mp3", "MfReaderMore.AudioFileRowsReplay", false},
    {"-- pcm16.wav", "MfReaderMore.AudioFileRowsReplay", false},
    {"-- ext51.wav", "MfReaderMore.AudioFileRowsReplay", false},
    {"-- frag.mp4", "MfReaderMore.AudioFileRowsReplay", false},
    {"-- hevc.mp4", "MfReaderMore.AudioFileRowsReplay", false},
    {"-- frag.mp4 video", "MfReaderMore.VideoFileRowsReplay", false},
    {"-- hevc.mp4 video", "MfReaderMore.VideoFileRowsReplay", false},
    {"-- avc3.mp4 video", "MfReaderMore.VideoFileRowsReplay", false},
    {"-- av.mp4 selection", "MfReaderMore.SelectionAndDrainRowsReplay", false},
    {"-- gap.mp4 ticks", "MfReaderMore.GapTickRowsReplay", false},  // deviation: one read fewer
    {"-- av.mp4 drain", "MfReaderMore.SelectionAndDrainRowsReplay", false},
    {"-- presentation attributes", "MfReaderMore.PresentationAttributeRowsReplay", false},
    {"-- a.m4a services and transforms", "MfReaderMore.ServicesAndTransformRowsReplay", false},
    {"-- creation attributes", "MfReaderMore.CreationAttributeRowsReplay", false},
    {"-- byte stream references", "MfReaderMore.ByteStreamReferenceRowsReplay", false},  // deviation: 2 vs 3 refs
};

struct RowOwner {
    const char* section;  // "" = any section
    const char* prefix;
    const char* test;  // null = not reproduced
    const char* reason;
};
const RowOwner kRowOwners[] = {
    // The adapter's identity rows (winoracle's device, not Vitreo's Metal one).
    {"Reader D3D", "D3D11CreateDevice(", nullptr, "the oracle adapter's environment"},
    {"Reader D3D", "driver: ", nullptr, "the oracle adapter's identity"},
    {"Reader D3D", "feature level: ", nullptr, "the oracle adapter's identity"},
    {"VP D3D", "D3D11CreateDevice(", nullptr, "the oracle adapter's environment"},
    {"VP D3D", "driver: ", nullptr, "the oracle adapter's identity"},
    {"VP D3D", "feature level: ", nullptr, "the oracle adapter's identity"},
    // Deviation: the undocumented QI the Windows reader makes.
    {"Reader custom source", "", "MfReaderGuestSource.EveryCustomSourceRowReplays",
     "the QI({7f02a37e-...}) rows are removed by the replay (deviation)"},
    // The four BLOCKS rows (decision 2).
    {"Reader seek flush", "after unsupported time format seek", "MfReaderSync.BlocksRowsContinueInVitreo",
     "BLOCKS on Windows: Vitreo continues"},
    {"Reader seek flush", "decoded: after Flush(", "MfReaderSync.BlocksRowsContinueInVitreo",
     "BLOCKS on Windows: Vitreo continues"},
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

struct Row {
    std::string section, chunk, line;
};
std::vector<Row> rows_of(const std::string& file) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + file, std::ios::binary);
    EXPECT_TRUE(in.good()) << file;
    std::vector<Row> out;
    std::string line, section, chunk;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (starts_with(line, "== ")) {
            section = line.substr(3);
            chunk.clear();
            continue;
        }
        if (starts_with(line, "bits: ")) continue;  // probe bookkeeping
        if (section == "Reader more" && starts_with(line, "-- ")) chunk = line;
        out.push_back({section, chunk, line});
    }
    return out;
}

const SectionOwner* section_owner(const std::string& base, const std::string& section) {
    const SectionOwner* best = nullptr;
    for (const auto& s : kSections) {
        if (base != s.file) continue;
        const std::string name = s.section;
        if (name == section) return &s;
        if (!name.empty() && name.back() == '*' && starts_with(section, name.substr(0, name.size() - 1))) best = &s;
    }
    return best;
}

TEST(MfM5Replay, EveryRecordedRowHasAnOwner) {
    for (const auto& s : kSections)
        if (s.test) EXPECT_TRUE(test_exists(s.test)) << s.test << " (owner of '" << s.section << "')";
    for (const auto& c : kReaderMore)
        if (c.test) EXPECT_TRUE(test_exists(c.test)) << c.test << " (owner of '" << c.chunk << "')";
    for (const auto& r : kRowOwners)
        if (r.test) EXPECT_TRUE(test_exists(r.test)) << r.test << " (owner of '" << r.prefix << "')";
    const auto names = mediatest::container_names();
    usize rows = 0, owned = 0, excused = 0, owed = 0;
    for (const char* base : {"mf_reader_probe", "mf_m5_source_probe", "mf_m5_converter_probe", "mf_m5_fix_probe",
                             "mf_m5_fix2_probe", "mf_m5_fix3_probe"}) {
        for (const char* bits : {"64", "32"}) {
            const std::string file = std::string(base) + bits + ".expected";
            std::set<std::string> checked_sources;
            for (const auto& r : rows_of(file)) {
                ++rows;
                const RowOwner* ro = nullptr;
                for (const auto& o : kRowOwners)
                    if ((o.section[0] == 0 || r.section == o.section) && o.prefix[0] != 0 && starts_with(r.line, o.prefix))
                        ro = &o;
                if (ro) {
                    ++(ro->test ? owned : excused);
                    continue;
                }
                if (r.section == "Reader more") {
                    const ChunkOwner* co = nullptr;
                    for (const auto& c : kReaderMore)
                        if (r.chunk == c.chunk) co = &c;
                    EXPECT_NE(co, nullptr) << file << " [Reader more] " << r.chunk << ": no owner for '" << r.line << "'";
                    if (co) ++(co->owed ? owed : owned);
                    continue;
                }
                const SectionOwner* so = section_owner(base, r.section);
                EXPECT_NE(so, nullptr) << file << " [" << r.section << "]: no owner for '" << r.line << "'";
                if (!so) continue;
                ++(so->test ? owned : excused);
                if (std::string(so->section) == "Source *" && checked_sources.insert(r.section).second) {
                    const std::string f = r.section.substr(7);
                    EXPECT_NE(std::find(names.begin(), names.end(), f), names.end())
                        << file << ": '" << r.section << "' names a file the test media does not generate";
                }
            }
        }
    }
    std::printf("[ MfM5Replay ] rows=%zu owned=%zu excused=%zu owed=%zu\n", rows, owned, excused, owed);
    EXPECT_GT(rows, 5000u);
    EXPECT_GT(owned, 10 * (excused + owed));
}

// ---- catalogue promises ---------------------------------------------------------------------

class MfM5Catalogue : public MftVideoConvFixture {
protected:
    GuestAddr make_conv() override { return 0; }
    const char* conv_name() const override { return "VP"; }
    GuestAddr make(const MfGuid& clsid) {
        const GuestAddr out = out_ptr();
        u32 h = 0x80004005u;
        if (clsid == mft::CLSID_VideoProcessorMFT) h = MfVideoProcessorMft::create(mgr, marshaler, mft::IID_IMFTransform, out);
        else if (clsid == mft::CLSID_CColorConvertDMO) h = MfColorConverterMft::create(mgr, marshaler, mft::IID_IMFTransform, out);
        else if (clsid == mft::CLSID_CResamplerMediaObject) h = MfResamplerMft::create(mgr, marshaler, mft::IID_IMFTransform, out);
        EXPECT_EQ(h, S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(out));
    }
    GuestAddr audio(const MfGuid& sub) {
        mfconv::Items t;
        const bool flt = sub == mfguid::MFAudioFormat_Float;
        mfconv::put_guid(t, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Audio);
        mfconv::put_guid(t, mfguid::MF_MT_SUBTYPE, sub);
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_NUM_CHANNELS, 2);
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_BITS_PER_SAMPLE, flt ? 32 : 16);
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_BLOCK_ALIGNMENT, flt ? 8 : 4);
        mfconv::put_u32(t, mfguid::MF_MT_AUDIO_AVG_BYTES_PER_SECOND, flt ? 384000 : 192000);
        return new_type(t);
    }
};

TEST_P(MfM5Catalogue, CataloguePromisesKept) {
    // Subtypes the catalogue lists (Windows' registry does) that Windows' own
    // converter refuses as a type, each with the recorded row.
    std::map<std::string, const char*> refused = {
        {"VP in 420O", "mf_m5_converter_probe VP types: \"SetInputType(420O 176x144) -> c00d36b4\""},
    };
    // The registry advertises the colour converter's RGB subtypes as D3DFORMAT
    // values on the DirectShow base ({00000016-524f-11ce-9f53-0020af0ba770}
    // ...; mf_m2_registry_probe "catalogue video effect CLSID_CColorConvertDMO"),
    // where the converter itself lists the MFVideoFormat_RGB* GUIDs ("CC
    // unconfigured input types: ... RGB32 RGB565 ... RGB24 RGB555
    // {e436eb7a-...}"): whether it takes the registry form is unrecorded.
    for (const char* d : {"14", "16", "17", "18", "29"})
        for (const char* side : {"in", "out"})
            refused[std::string("CC ") + side + " {000000" + d + "-524f-11ce-9f53-0020af0ba770}"] =
                "unrecorded: the CC never lists this form";
    std::vector<std::string> broken;
    for (const auto& e : mft_catalogue()) {
        if (!e.clsid) continue;
        const MfGuid clsid = *e.clsid;
        if (!(clsid == mft::CLSID_VideoProcessorMFT || clsid == mft::CLSID_CColorConvertDMO ||
              clsid == mft::CLSID_CResamplerMediaObject))
            continue;
        const bool video = e.category != mft::MFT_CATEGORY_AUDIO_EFFECT;
        const std::string who = clsid == mft::CLSID_VideoProcessorMFT ? "VP" : clsid == mft::CLSID_CColorConvertDMO ? "CC" : "Resampler";
        const auto type_of = [&](const MfGuid& sub) { return video ? vtype(sub, W, H) : audio(sub); };
        const MfGuid partner = video ? mft::MFVideoFormat_NV12 : mfguid::MFAudioFormat_PCM;
        for (const auto& in : e.inputs) {
            const GuestAddr t = make(clsid);
            const u32 h = T(t, kTSetInputType, {0, type_of(in.subtype), 0});
            const std::string key = who + " in " + vshort(in.subtype);
            if (h != S_OK_HR && !refused.count(key)) broken.push_back(key + " -> " + hex8(h));
            (void)release(MfIface::Transform, t);
        }
        // An output is kept when some catalogue input the converter takes is
        // a partner for it (the recorded accept matrix decides: "VP after NV12
        // output types: ...", "== VP conversions").
        for (const auto& out : e.outputs) {
            u32 h = 0x80004005u;
            std::vector<MfGuid> partners{partner};
            for (const auto& in : e.inputs) partners.push_back(in.subtype);
            for (const MfGuid& p : partners) {
                const GuestAddr t = make(clsid);
                if (T(t, kTSetInputType, {0, type_of(p), 0}) == S_OK_HR) h = T(t, kTSetOutputType, {0, type_of(out.subtype), 0});
                (void)release(MfIface::Transform, t);
                if (h == S_OK_HR) break;
            }
            const std::string key = who + " out " + vshort(out.subtype);
            if (h != S_OK_HR && !refused.count(key)) broken.push_back(key + " -> " + hex8(h));
        }
    }
    EXPECT_TRUE(broken.empty()) << [&] {
        std::string s;
        for (const auto& b : broken) s += b + "\n";
        return s;
    }();
}

INSTANTIATE_TEST_SUITE_P(, MfM5Catalogue, ::testing::Bool(), bits_name);

}  // namespace
}  // namespace vitreo::winapi::mftest
