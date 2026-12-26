// SPDX-License-Identifier: LGPL-2.1-only
//
// Every row of the M6 recording mf_m6_session_probe{64,32} has an owner: a named
// test that replays its section, an entry excused with its reason, or an OWED entry
// naming what is still missing. A row nobody owns fails, so a
// re-recording that adds a section has to add its replay. Modelled on
// MfM5Replay.EveryRecordedRowHasAnOwner.
#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

namespace {

struct SectionOwner {
    const char* section;  // "== <section>"
    const char* test;     // "Suite.Test"; null = excused or owed
    const char* reason;   // why, when test is null; "OWED: ..." for owed work
};

const SectionOwner kSections[] = {
    {"Environment", nullptr, "probe bookkeeping"},
    {"Topology objects", "MfTopologyTest.ObjectsRowsReplay", nullptr},
    {"Topology nodes", "MfTopologyTest.NodesRowsReplay", nullptr},
    {"Topology clone", "MfTopologyTest.CloneRowsReplay", nullptr},
    {"TopoLoader errors", "MfTopoLoaderTest.ErrorRowsReplay", nullptr},
    {"TopoLoader branches", "MfTopoLoaderTest.BranchRowsReplay", nullptr},
    {"TopoLoader attributes", "MfTopoLoaderTest.AttributeRowsReplay", nullptr},
    {"System time source", "MfClockTest.SystemTimeSourceRowsReplay", nullptr},
    {"Clock", "MfClockTest.ClockRowsReplay", nullptr},
    {"Clock timers", "MfClockTest.TimerRowsReplay", nullptr},
    {"Small exports", "MfM6SmallExportsTest.TableRefusalsAsRecorded", nullptr},
    {"Simple type handler", "MfM6SmallExportsTest.SimpleTypeHandlerRowsReplay", nullptr},
    {"Sink identity", "MfM6GetService.GetServiceOnEveryObjectThatImplementsIt", nullptr},
    {"Sample copier", "MfM6CopierQualityTest.CopierRowsReplay", nullptr},
    {"Quality", "MfM6CopierQualityTest.QualityRowsReplay", nullptr},
    {"Grabber", "MfSampleGrabberTest.GrabberRowsReplay", nullptr},
    {"Session queue", "MfSessionTest.QueueRowsReplay", nullptr},
    {"Session errors", "MfSessionTest.ErrorRowsReplay", nullptr},
    {"Session rates", "MfSessionTest.RateRowsReplay", nullptr},
    {"Session seek", "MfSessionTest.SeekRowsReplay", nullptr},
    {"Session services", "MfSessionTest.ServicesRowsReplay", nullptr},
    {"Session config", "MfSessionConfigTest.CreateRowsReplay", nullptr},
    {"Session custom sink", "MfTopoLoaderTest.CustomSinkRowsReplay", nullptr},
    {"Session custom sink streaming", "MfSessionCustomSinkTest.StreamingRowsReplay", nullptr},
    {"Session aggregate source", "MfAggregateSourceTest.AggregateRowsReplay", nullptr},
    {"Session aggregate as sequencer", "MfSequencerTest.AggregateAsSequencerRowsReplay", nullptr},
    {"Session sequencer", "MfSequencerTest.SequencerWithUpdateRowsReplay", nullptr},
    {"Session sequencer without update", "MfSequencerTest.SequencerWithoutUpdateRowsReplay", nullptr},
    {"Session sequencer arguments", "MfSequencerTest.ArgumentRowsReplay", nullptr},
    {"Session sequencer skip", "MfSequencerTest.SkipWhilePlayingRowsReplay", nullptr},
    {"Session sequencer foreign topology", "MfSequencerTest.ForeignTopologyRowsReplay", nullptr},
    {"Session rate components", "MfM6RateComponents.RateComponentRowsReplay", nullptr},
    {"SAR", "MfAudioRendererTest.SarRowsReplay", nullptr},
    {"SAR no endpoint", "MfAudioRendererTest.NoEndpointRowsReplay", nullptr},
    {"SAR session", "MfSarSessionTest.SarSessionRowsReplay", nullptr},
    {"EVR", "EvrSinkTest.EvrRowsReplay", nullptr},
    {"EVR quality and processor", "EvrSinkTest.QualityAndProcessorRowsReplay", nullptr},
    {"EVR processor modes", "EvrSinkTest.ProcessorModesRowsReplay", nullptr},
    // The replay leaves out the D3D-aware source / decoder node rows of
    // Windows' D3D-aware decoder (design decision 6: Vitreo's are not).
    {"EVR session", "MfEvrSessionTest.EvrSessionRowsReplay", nullptr},
    // Replays all but the D3D-aware source / decoder node values (design
    // decision 6) and the activates' IPersistStream rows.
    {"Renderer activate ids", "MfEvrSessionTest.RendererActivateIdsRowsReplay", nullptr},
    // Rows 0..33 (factories); the "plugins ..." rows are owned per row below.
    {"EVR plugins", "EvrPlugins.FactoryRowsReplay", nullptr},
    {"DXVA2 manager", "Dxva2ManagerTest.ManagerRowsReplay", nullptr},
    {"EVR event sink", "EvrHostedPresenter.EventSinkSectionReplay", nullptr},
    // The wrapper's call protocol row for row (one EXCUSED DRAIN row each,
    // in the test); answering and D3D-aware wrappers record the success
    // paths (mf_transform_protocol.hpp).
    {"EVR software decoder session", "MfEvrSessionTest.SoftwareDecoderRowsReplay", nullptr},
    {"EVR answering decoder session", "MfEvrSessionTest.AnsweringDecoderRowsReplay", nullptr},
    {"Session attribute copy", "MfEvrSessionTest.AttributeCopyRowsReplay", nullptr},
    {"EVR unrecorded answers decoder session", "MfEvrSessionTest.MoreAnswersDecoderRowsReplay", nullptr},
    {"EVR unrecorded property bag decoder session", "MfEvrSessionTest.PropertyBagDecoderRowsReplay", nullptr},
    {"EVR unrecorded clock decoder session", "MfEvrSessionTest.ClockDecoderRowsReplay", nullptr},
    {"EVR unrecorded processor control decoder session", "MfEvrSessionTest.ProcessorControlDecoderRowsReplay", nullptr},
    {"EVR quality values decoder session", "MfEvrSessionTest.QualityValuesDecoderRowsReplay", nullptr},
    {"EVR activate answering decoder session", "MfEvrSessionTest.ActivateAnsweringDecoderRowsReplay", nullptr},
    {"EVR slow decoder session", "MfEvrSessionTest.SlowDecoderRowsReplay", nullptr},
    {"EVR activate locked 1 decoder session", "MfEvrSessionTest.ActivateLockedDecoderRowsReplay", nullptr},
    {"EVR activate locked 0 decoder session", "MfEvrSessionTest.ActivateUnlockedDecoderRowsReplay", nullptr},
    {"EVR scrub session", "MfEvrSessionTest.ScrubSessionDefaultPresenterRowsReplay", nullptr},
    // The operations' rows and every phase's rate rows (kRowOwners below).
    {"EVR rate phases", "MfEvrRatePhasesTest.RunDRowsReplay", nullptr},
    {"EVR end timing", "MfEvrEndTimingTest.RunRowsReplay", nullptr},
    {"EVR D3D aware decoder session", "MfEvrSessionTest.D3DAwareDecoderRowsReplay", nullptr},
    {"Class factories", "EvrClassFactories.ClassFactoryRowsReplay", nullptr},
    {"Class factories no display device", "EvrClassFactories.NoDisplayDeviceRowsReplay", nullptr},
};

struct RowOwner {
    const char* section;
    const char* prefix;
    const char* test;  // null = owed
    const char* reason;
    const char* contains = nullptr;  // set: the row must also contain it
};
// First match wins.
const RowOwner kRowOwners[] = {
    {"EVR plugins", "plugins probe window", "EvrPlugins.FactoryRowsReplay", nullptr},
    {"EVR plugins", "plugins presenter ", "EvrHostedPresenter.PluginRowsReplay", nullptr},
    {"EVR plugins", "plugins probe presenter ", nullptr, "probe bookkeeping (the probe presenter's own D3D9Ex device)"},
    {"EVR plugins", "plugins mixer ", "EvrHostedMixer.PluginRowsReplay", nullptr},
    // The EVR's IMediaEventSink: what each Notify raises, through the sink.
    {"EVR event sink", "events probe window", nullptr, "probe bookkeeping (the probe's window)"},
    {"EVR event sink", "plugins probe presenter ", nullptr, "probe bookkeeping (the probe presenter's own D3D9Ex device)"},
    // The stream sink's allocator: the sink half row for row; of the session
    // half the pool rows (resolved / paused / stopped / closed) and the
    // session's own rows are replayed.
    {"EVR stream sink allocator", "ssa session resolved", "MfEvrSessionTest.SoftwareDecoderRowsReplay", nullptr},
    {"EVR stream sink allocator", "ssa session stopped GetFreeSampleCount", "MfEvrSessionTest.SoftwareDecoderRowsReplay", nullptr},
    {"EVR stream sink allocator", "ssa session closed GetFreeSampleCount", "MfEvrSessionTest.SoftwareDecoderRowsReplay", nullptr},
    {"EVR stream sink allocator", "ssa session paused GetFreeSampleCount", "MfEvrSessionTest.SoftwareDecoderRowsReplay", nullptr},
    {"EVR stream sink allocator", "ssa session ", "MfEvrSessionTest.SoftwareDecoderRowsReplay", nullptr},
    {"EVR stream sink allocator", "ssa ", "EvrPlugins.StreamSinkAllocatorRowsReplay", nullptr},
    // Scrubbing (SetRate(0) + Start): both presenters' halves row for row,
    // the probe presenter's IMFRateSupport queries as their own sequence per
    // phase (thread-timed on Windows).
    {"EVR scrub session", "scrub default presenter ", "MfEvrSessionTest.ScrubSessionDefaultPresenterRowsReplay", nullptr},
    {"EVR scrub session", "plugins probe presenter ", nullptr, "probe bookkeeping (the probe presenter's own D3D9Ex device)"},
    {"EVR scrub session", "scrub probe presenter ", "MfEvrHostedSessionTest.ScrubSessionProbePresenterRowsReplay", nullptr},
    // The trusted-video check and the session's rate queries (plan pass 29).
    {"EVR rate probe", "trusted default ", "EvrPlugins.TrustedVideoPluginDefaultsRowsReplay", nullptr},
    {"EVR rate probe", "plugins probe presenter ", nullptr, "probe bookkeeping (the probe presenter's own D3D9Ex device)"},
    {"EVR rate probe", "trusted pair ", "EvrHostedMixer.TrustedPairRowsReplay", nullptr},
    {"EVR rate probe", "trusted mixer ", "EvrHostedMixer.TrustedMixerRowsReplay", nullptr},
    {"EVR rate probe", "trusted bracket ", "MfEvrHostedSessionTest.RateProbeRowsReplay", nullptr},
    {"EVR rate probe", "trusted ", nullptr,
     "placing study: the IEVRTrustedVideoPlugin QI ends InitializeRenderer whatever ran before; the same rows are "
     "replayed by EvrHostedPresenter.PluginRowsReplay and the scrub session replay"},
    {"EVR rate probe", "rate probe ", "MfEvrHostedSessionTest.RateProbeRowsReplay", nullptr},
    // Where the session's rate evaluations come from (plan pass 30).
    {"EVR rate phases", "plugins probe presenter ", nullptr, "probe bookkeeping (the probe presenter's own D3D9Ex device)"},
    {"EVR rate phases", "phases a ", "MfEvrRatePhasesTest.RunARowsReplay", nullptr, " call: QI(presenter) IID_IMFRateSupport"},
    {"EVR rate phases", "phases a ", "MfEvrRatePhasesTest.RunARowsReplay", nullptr, " call: GetFastestRate("},
    {"EVR rate phases", "phases a ", "MfEvrRatePhasesTest.RunARowsReplay", nullptr, " call: IsRateSupported("},
    {"EVR rate phases", "phases b ", "MfEvrRatePhasesTest.RunBRowsReplay", nullptr, " call: QI(presenter) IID_IMFRateSupport"},
    {"EVR rate phases", "phases b ", "MfEvrRatePhasesTest.RunBRowsReplay", nullptr, " call: GetFastestRate("},
    {"EVR rate phases", "phases b ", "MfEvrRatePhasesTest.RunBRowsReplay", nullptr, " call: IsRateSupported("},
    {"EVR rate phases", "phases c ", "MfEvrRatePhasesTest.RunCRowsReplay", nullptr, " call: QI(presenter) IID_IMFRateSupport"},
    {"EVR rate phases", "phases c ", "MfEvrRatePhasesTest.RunCRowsReplay", nullptr, " call: GetFastestRate("},
    {"EVR rate phases", "phases c ", "MfEvrRatePhasesTest.RunCRowsReplay", nullptr, " call: IsRateSupported("},
    {"EVR rate phases", "phases d ", "MfEvrRatePhasesTest.RunDRowsReplay", nullptr, " call: QI(presenter) IID_IMFRateSupport"},
    {"EVR rate phases", "phases d ", "MfEvrRatePhasesTest.RunDRowsReplay", nullptr, " call: GetFastestRate("},
    {"EVR rate phases", "phases d ", "MfEvrRatePhasesTest.RunDRowsReplay", nullptr, " call: IsRateSupported("},
    {"EVR rate phases", "phases ", nullptr,
     "the frame pulls and clock calls of each phase follow the probe's real-time settles (the media plays out within "
     "them on Windows); the same protocol is replayed by EvrHostedPresenter.PluginRowsReplay and the scrub replay",
     " call: "},
    {"EVR rate phases", "phases ", nullptr,
     "the session's events of a run whose media plays out in real time within the probe's settles (the event order "
     "is replayed by the EVR session and scrub replays)",
     " event "},
    {"EVR rate phases", "phases a ", "MfEvrRatePhasesTest.RunARowsReplay", nullptr},
    {"EVR rate phases", "phases b ", "MfEvrRatePhasesTest.RunBRowsReplay", nullptr},
    {"EVR rate phases", "phases c ", "MfEvrRatePhasesTest.RunCRowsReplay", nullptr},
    // When the hosted EVR's end-of-segment marker comes (plan pass 31).
    {"EVR end timing", "plugins probe presenter ", nullptr, "probe bookkeeping (the probe presenter's own D3D9Ex device)"},
    {"EVR end timing", "end run ", "MfEvrEndTimingTest.RunRowsReplay", nullptr},
    {"EVR end timing", "end paused ", "MfEvrEndTimingTest.PausedRowsReplay", nullptr},
    {"EVR end timing", "end rate 2 ", "MfEvrEndTimingTest.Rate2RowsReplay", nullptr},
    {"EVR end timing", "end seek ", "MfEvrEndTimingTest.SeekRowsReplay", nullptr},
};

bool starts_with(const std::string& s, const std::string& p) { return s.rfind(p, 0) == 0; }

bool test_exists(const std::string& owner) {
    const std::size_t dot = owner.find('.');
    const std::string suite = owner.substr(0, dot), test = owner.substr(dot + 1);
    const auto* u = ::testing::UnitTest::GetInstance();
    for (int i = 0; i < u->total_test_suite_count(); ++i) {
        const auto* s = u->GetTestSuite(i);
        const std::string sn = s->name();
        // Parameterized suites are "<prefix>/<Suite>".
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
    std::string section, line;
};
std::vector<Row> rows_of(const std::string& file) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + file, std::ios::binary);
    EXPECT_TRUE(in.good()) << file;
    std::vector<Row> out;
    std::string line, section;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (starts_with(line, "== ")) {
            section = line.substr(3);
            continue;
        }
        out.push_back({section, line});
    }
    return out;
}

TEST(MfM6Replay, EveryRecordedRowHasAnOwner) {
    for (const auto& s : kSections)
        if (s.test) EXPECT_TRUE(test_exists(s.test)) << s.test << " (owner of '" << s.section << "')";
    for (const auto& r : kRowOwners)
        if (r.test) EXPECT_TRUE(test_exists(r.test)) << r.test << " (owner of '" << r.prefix << "')";
    std::size_t rows = 0, owned = 0, excused = 0, owed = 0;
    auto count = [&](const char* test, const char* reason) {
        if (test) ++owned;
        else if (reason && starts_with(reason, "OWED")) ++owed;
        else ++excused;
    };
    for (const char* bits : {"64", "32"}) {
        const std::string file = std::string("mf_m6_session_probe") + bits + ".expected";
        for (const auto& r : rows_of(file)) {
            ++rows;
            const RowOwner* ro = nullptr;
            for (const auto& o : kRowOwners)
                if (!ro && r.section == o.section && starts_with(r.line, o.prefix) &&
                    (!o.contains || r.line.find(o.contains) != std::string::npos))
                    ro = &o;
            if (ro) {
                count(ro->test, ro->reason);
                continue;
            }
            const SectionOwner* so = nullptr;
            for (const auto& s : kSections)
                if (r.section == s.section) so = &s;
            EXPECT_NE(so, nullptr) << file << " [" << r.section << "]: no owner for '" << r.line << "'";
            if (so) count(so->test, so->reason);
        }
    }
    std::printf("[ MfM6Replay ] rows=%zu owned=%zu excused=%zu owed=%zu\n", rows, owned, excused, owed);
    EXPECT_GT(rows, 10000u);
    EXPECT_GT(owned, 4 * (excused + owed));
}

}  // namespace
